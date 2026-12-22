"""Fake Moonraker + CoreXY printer: checks every move and records what the motors would play."""
import json, math, re, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
SPEED = float(sys.argv[2]) if len(sys.argv) > 2 else 1.0        # >1: faster than real time
P = dict(x=150., y=100., z=5., homed="", acc=20000., mcr=.5, z0=0., state="standby", idle="Ready")
LOG, NOTES, ERR = [], [], []; GEAR = [[[2.4, 1.0]]]; BW = dict(x=100, y=120, z=100); FAIL = [0]; NOBW = [0]
ahead = [0.0]; lock = threading.Lock()
part = []
def flush():
    """One straight XY line = one note, also when the bass changes along it (as Klipper's look-ahead joins it)."""
    if not part: return
    v = part[0]["v"]; D = sum(p["d"] for p in part); xy = part[0]["key"] is not None
    a = min([P["acc"]] + [300 / p["r"] for p in part if p["r"]]) if xy else 300
    if xy and len({p["up"] for p in part if p["r"]}) > 1: ERR.append("bed turns at full speed")
    if any(abs(p["v"] - v) > .05 for p in part): ERR.append("melody speed changes inside a note")
    if D >= v * v / a: T = D / v + v / a; ta = v / a
    else: T = 2 * (D / a) ** .5; ta = T / 2; v = a * ta
    def when(s):
        if s <= v * ta / 2: return (2 * s / a) ** .5
        if s <= D - v * ta / 2: return ta / 2 + s / v
        return T - (max(0, 2 * (D - s) / a)) ** .5
    s = 0; segs = []
    for p in part: segs.append((p["vz"] / (8 / 2.4 / 200), when(s), when(s + p["d"]))); s += p["d"]
    NOTES.append(dict(f=v / (40.4 / 200) if xy else 0, t=T, segs=segs)); ahead[0] += T; part.clear()
def run(script):
    for l in script.split("\n"):
        LOG.append(l)
        if l == "G28":
            time.sleep(.3); P.update(x=130., y=130., z=10., homed="xyz")
        elif l.startswith("G1"):
            f = float(re.search(r"F([\d.]+)", l)[1]) / 60; o = dict(P)
            for a, v in re.findall(r"([XYZ])([-\d.]+)", l): P[a.lower()] = float(v)
            if not P["homed"]: ERR.append("not homed")
            dx, dy, dz = (P[k] - o[k] for k in "xyz")
            if P["acc"] == 8000:
                if dx and dy: ERR.append("diagonal " + l)
                if not (50 <= P["x"] <= 220 and 45 <= P["y"] <= 205): ERR.append("out of window " + l)
                if not (P["z0"] - 1e-6 <= P["z"] <= P["z0"] + 30.001 and P["z"] <= 250): ERR.append("bed out of range " + l)
                d = abs(dx + dy); r = abs(dz) / d if d else 0
                vz = f * abs(dz) / math.hypot(d, dz)
                if vz > 20: ERR.append("bed too fast " + l)
                key = (bool(dx), dx + dy > 0) if d else None
                if not d or not part or part[0]["key"] != key: flush()
                part.append(dict(key=key, d=d or abs(dz), v=f / math.hypot(1, r) if d else vz, vz=vz, r=r, up=dz > 0))
                if not d: flush()
            else: P["z0"] = P["z"]
        elif l.startswith("G4"):
            flush(); t = float(l[4:]) / 1000
            if t < .0011: continue
            NOTES.append(dict(f=0, t=t, segs=[(0, 0, t)])); ahead[0] += t
        elif l == "M400": flush()
        elif l == "M84": P["homed"] = ""
        elif l.startswith("MCLIB_SET_BANDWIDTH"):
            if script.split("\n")[0] != "M400" or part: ERR.append("bandwidth changed while moving")
            if FAIL[0]: raise RuntimeError("firmware has no mclib_set_pi_scale")
            BW[re.search("stepper_(.)", l)[1]] = int(re.search(r"PERCENT=(\d+)", l)[1])
        elif l.startswith("SET_VELOCITY_LIMIT"):
            P["acc"] = float(re.search(r"ACCEL=([\d.]+)", l)[1]); m = re.search(r"RATIO=([\d.]+)", l)
            if m: P["mcr"] = float(m[1])
    while ahead[0] > 2:                 # Klipper's move buffer
        time.sleep(.05 / SPEED); ahead[0] -= .05
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def out(self, o, c=200):
        b = json.dumps(o).encode(); self.send_response(c); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        if self.path == "/log": return self.out(dict(log=LOG, notes=NOTES, err=ERR, p=P, bw=BW))
        if self.path.startswith("/set?"):
            k, v = self.path[5:].split("=")
            if k == "fail": FAIL[0] = int(v); return self.out({})
            if k == "nobw": NOBW[0] = int(v); return self.out({})
            if k == "gear": GEAR[0] = json.loads(urllib.parse.unquote(v)); return self.out({})
            P[k] = float(v) if k in "xyz" else v; return self.out({})
        if self.path == "/clear": LOG.clear(); NOTES.clear(); ERR.clear(); return self.out({})
        s = {"gcode_macro A": {"gcode": 'x "stepper_x": {"rotation_distance": 1} \\ }'}}
        st = {"print_stats": {"state": P["state"]}, "idle_timeout": {"state": P["idle"]},
              "toolhead": {"homed_axes": P["homed"], "position": [P["x"], P["y"], P["z"], 0], "max_accel": P["acc"], "minimum_cruise_ratio": P["mcr"],
                           "axis_minimum": [-2, -5, -10, 0], "axis_maximum": [310, 260, 260, 0]}}
        if "configfile" in self.path:
            s.update({"mclib stepper_" + a: {"run_current": 1.8, **({} if NOBW[0] else {"current_bandwidth": 100 if a != "y" else 120})} for a in "xyz"}); s.update({ "stepper_x": {"rotation_distance": 40.4, "full_steps_per_rotation": 200},
                      "stepper_z": {"rotation_distance": 8.0, "full_steps_per_rotation": 200, "gear_ratio": GEAR[0], "x": 7},
                      "printer": {"max_z_velocity": 20.0, "max_z_accel": 300.0, "max_accel": 30000.0, "max_velocity": 600.0}, "pad": "z" * 400000}); st = {"configfile": {"settings": s}}
        self.out({"result": {"eventtime": 1.0, "status": st}})
    def do_POST(self):
        b = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        try:
            with lock: run(b["script"])
        except RuntimeError as e: return self.out({"error": {"code": 400, "message": str(e)}}, 400)
        self.out({"result": "ok"})
ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
