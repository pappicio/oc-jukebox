"""Fake Moonraker + CoreXY printer: checks every move and records what the motors would play."""
import json, re, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
SPEED = float(sys.argv[2]) if len(sys.argv) > 2 else 1.0        # >1: faster than real time
P = dict(x=150., y=100., z=5., homed="", acc=20000., mcr=.5, state="standby", idle="Ready")
LOG, NOTES, ERR = [], [], []
ahead = [0.0]; lock = threading.Lock()
def run(script):
    for l in script.split("\n"):
        LOG.append(l)
        if l == "G28":
            time.sleep(.3); P.update(x=130., y=130., z=10., homed="xyz")
        elif l.startswith("G1"):
            f = float(re.search(r"F([\d.]+)", l)[1]) / 60; o = dict(P)
            for a, v in re.findall(r"([XYZ])([-\d.]+)", l): P[a.lower()] = float(v)
            if not P["homed"]: ERR.append("not homed")
            d = max(abs(P["x"] - o["x"]), abs(P["y"] - o["y"]))
            if d and P["acc"] == 8000:
                if (P["x"] != o["x"]) and (P["y"] != o["y"]): ERR.append("diagonal " + l)
                if not (50 <= P["x"] <= 220 and 45 <= P["y"] <= 205): ERR.append("out of window " + l)
                if P["z"] < 50: ERR.append("bed too high")
                a = P["acc"]; t = d / f + f / a if d >= f * f / a else 2 * (d / a) ** .5
                NOTES.append((f / (40.4 / 200), t)); ahead[0] += t
        elif l.startswith("G4"):
            t = float(l[4:]) / 1000; NOTES.append((0, t)); ahead[0] += t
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
        if self.path == "/log": return self.out(dict(log=LOG, notes=NOTES, err=ERR, p=P))
        if self.path.startswith("/set?"):
            k, v = self.path[5:].split("="); P[k] = float(v) if k in "xyz" else v; return self.out({})
        if self.path == "/clear": LOG.clear(); NOTES.clear(); ERR.clear(); return self.out({})
        s = {"gcode_macro A": {"gcode": 'x "stepper_x": {"rotation_distance": 1} \\ }'}}
        st = {"print_stats": {"state": P["state"]}, "idle_timeout": {"state": P["idle"]},
              "toolhead": {"homed_axes": P["homed"], "position": [P["x"], P["y"], P["z"], 0], "max_accel": P["acc"], "minimum_cruise_ratio": P["mcr"],
                           "axis_minimum": [-2, -5, -10, 0], "axis_maximum": [310, 260, 260, 0]}}
        if "configfile" in self.path:
            s.update({"mclib stepper_x": {"run_current": 1.8}, "stepper_x": {"rotation_distance": 40.4, "full_steps_per_rotation": 200},
                      "printer": {"max_accel": 30000.0, "max_velocity": 600.0}, "pad": "z" * 400000}); st = {"configfile": {"settings": s}}
        self.out({"result": {"eventtime": 1.0, "status": st}})
    def do_POST(self):
        b = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        with lock: run(b["script"])
        self.out({"result": "ok"})
ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
