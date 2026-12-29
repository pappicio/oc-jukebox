"""python3 test/run_tests.py <binary...>   (e.g. test/jb, or: qemu-mipsel-static test/ju-mips)"""
import json, math, os, shutil, subprocess, sys, time, urllib.request, urllib.error, urllib.parse
NORM = dict(x=100, y=120, z=100)
R = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); W = R + "/test/work"; shutil.rmtree(W, 1); os.makedirs(W)
fake = subprocess.Popen([sys.executable, R + "/test/fake_moonraker.py", "17199", "15"])
env = dict(os.environ, OC_JUKEBOX_DATA=W, OC_MOONRAKER_URL="http://127.0.0.1:17199")
d = subprocess.Popen(sys.argv[1:] + ["--dir", R, "--port", "18794"], env=env); time.sleep(1.5)
def req(u, body=None, h=True):
    q = urllib.request.Request(u, None if body is None else body.encode(), {"X-OC-Jukebox": "1"} if h else {})
    try: r = urllib.request.urlopen(q, timeout=20)
    except urllib.error.HTTPError as e: return e.code, json.loads(e.read())
    t = r.read().decode(); return r.status, json.loads(t) if "json" in r.headers.get("Content-Type", "json") else t
A = lambda p, *a: req("http://127.0.0.1:18794/" + p, *a); F = lambda p: req("http://127.0.0.1:17199/" + p)[1]
def idle(t=60):
    e = time.time() + t
    while time.time() < e:
        s = A("api/state")[1]
        if s["state"] == "idle": return s
        time.sleep(.1)
    raise SystemExit("timeout " + str(s))
def wait(st):
    for _ in range(200):
        if A("api/state")[1]["state"] == st: return
        time.sleep(.03)
    raise SystemExit("never " + st)
SEM = dict(c=0, d=2, e=4, f=5, g=7, a=9, b=11)
def expect(r, bass=0):
    n, h, *v = r.split(":"); v = v[bass]; h = dict(x.split("=") for x in h.split(",")); o = []
    for x in v.strip().split(","):
        dot = "." in x; x = x.replace(".", ""); i = 0
        while x[i].isdigit(): i += 1
        dur = 4 / int(x[:i] or h["d"]) * (1.5 if dot else 1); c = x[i]; rest = x[i + 1:]; sh = rest.startswith("#"); oc = rest.lstrip("#") or (4 if bass else h["o"])
        o.append((0 if c == "p" else 440 * 2 ** ((12 * (int(oc) + 1) + SEM[c] + sh - 69) / 12), dur * 60 / int(h["b"])))
    return o
try:
    songs = A("api/songs")[1]["songs"]; assert len(songs) == 9, len(songs)
    for s, ax in [(s, ax) for ax in (1, 2, 0) for s in songs]:
        A("api/settings", "axis=%d" % ax); F("clear"); assert A("api/play?id=" + s["id"], "")[0] == 200; st = idle(); assert not st["error"], st; l = F("log"); assert not l["err"], l["err"][:3]
        exp = expect(s["rtttl"]); bas = expect(s["rtttl"], 1); got = l["notes"]; i = 0
        assert abs(sum(t for _, t in exp) - sum(t for _, t in bas)) < 1e-6, ("lengths", s["id"], sum(t for _, t in exp), sum(t for _, t in bas))
        ends = []; e = 0
        for f, t in bas: e += t; ends.append((e, f))
        T0 = 0; hits = 0; worst = 0
        for f, t in exp:                                  # moves of one note add up to its length and pitch
            tot = 0
            while i < len(got) and tot < t - .006:
                g = got[i]; assert abs(g["f"] - f) < .5, (s["id"], i, g, f)
                for bf, a, b in g["segs"]:                # the bed plays the right note at the right time
                    m = T0 + tot + (a + b) / 2; want = next(x for e, x in ends if m < e); assert abs(bf - want) < .6, (s["id"], i, bf, want, m); hits += b - a if bf else 0
                tot += g["t"]; i += 1
            worst = max(worst, abs(tot - t)); assert abs(tot - t) < .006, (s["id"], tot, t); T0 += t
        assert i == len(got); assert l["log"][0] == "G28" and "G1 Z60.00 F600" in l["log"] and l["p"]["acc"] == 20000 and l["p"]["mcr"] == .5
        assert l["bw"] == NORM and l["log"][-1] == "M84" and "MCLIB_SET_BANDWIDTH STEPPER=stepper_z PERCENT=50" in l["log"]
        assert abs(hits - sum(t for f, t in bas if f)) < .05, hits
        used = {x[3] for x in l["log"] if x.startswith("G1 ") and x[3] in "XY" and not (" Y" in x[3:] and x[3] == "X")}; assert used == [set("XY"), {"X"}, {"Y"}][ax], used
        beats = sum(t for _, t in exp) * int(s["rtttl"].split("b=")[1].split(":")[0]) / 60
        print("ok", s["id"], ["X+Y", "only X", "only Y"][ax], sum(x == "G4 P1" for x in l["log"]), "stops,", len(exp), "notes", round(sum(t for _, t in exp), 1), "s", round(beats, 2), "beats", "vmax", round(max(f for f, _ in exp) * .202), "bass max %.1f mm/s" % (max(f for f, _ in bas) / 60), "worst time error %.1f ms" % (worst * 1000))
    # bass: other gear formats, off, lower, bed already near the bottom, slow melody
    def bassrun(q, z=None, gear=None):
        A("api/settings", q + ("&home=0" if z else "&home=1")); F("set?gear=" + urllib.parse.quote(json.dumps(gear if gear is not None else [[2.4, 1.0]]), safe=""))
        if z: F("set?homed=xyz"); F("set?z=%d" % z)
        F("clear"); A("api/play?id=u-tu_scendi_dalle_stelle", ""); e = idle(); assert not e["error"], e; l = F("log"); assert not l["err"], l["err"][:4]
        return max(x[0] for n in l["notes"] for x in n["segs"]), l
    top = bassrun("bass=1&bass_oct=0")[0]; assert abs(top - 466.2) < 1, top
    assert abs(bassrun("bass=1", gear="2.4:1")[0] - top) < 1 and abs(bassrun("bass_oct=-1")[0] - top / 2) < 1 and abs(bassrun("bass_oct=0", gear=[])[0] - 559.4) < 1
    assert bassrun("bass=0")[0] == 0; l = bassrun("bass=1", z=248)[1]; assert "G1 Z220.00 F600" in l["log"]; bassrun("octave=-2&tempo=50"); bassrun("octave=1&tempo=200&bass_oct=1")
    A("api/settings", "octave=0&tempo=100&bass=1&bass_oct=0&home=1"); F("set?gear=%5B%5B2.4,1.0%5D%5D"); print("ok bass options")
    J = lambda: (A("api/play?id=u-jingle_bells", ""), idle())[1]
    F("clear"); F("set?fail=1"); e = J(); l = F("log"); assert not e["error"] and len(l["notes"]) >= 51 and not l["err"], e; F("set?fail=0")
    F("clear"); F("set?nobw=1"); assert not J()["error"] and not any("MCLIB" in x for x in F("log")["log"]); F("set?nobw=0")
    A("api/settings", "loud=0&motors_off=0"); F("clear"); J(); l = F("log")["log"]; assert not any("MCLIB" in x for x in l) and "M84" not in l; A("api/settings", "loud=1&motors_off=1"); print("ok volume")
    # stop, next, repeat, double play
    A("api/play?id=u-jingle_bells&repeat=one", ""); wait("playing"); assert A("api/play?id=u-jingle_bells", "")[0] == 409; time.sleep(3)
    assert A("api/state")[1]["loop"] >= 1; A("api/next", ""); time.sleep(.6); assert A("api/state")[1]["song"] == "u-joy_to_the_world"
    A("api/stop", ""); s = idle(10); assert not s["error"]; l = F("log"); assert l["p"]["acc"] == 20000 and l["bw"] == NORM and l["log"][-1] == "M84"; print("ok repeat/next/stop")
    # a print starts, somebody moves the head, motors off, already printing, busy
    for k, v, msg in (("state", "printing", "print started"), ("x", "290", "moved the head"), ("homed", "", "turned off")):
        A("api/play?id=u-jingle_bells&repeat=one", ""); wait("playing"); F("clear"); F("set?%s=%s" % (k, v)); s = idle(10); assert msg in s["error"], s
        l = F("log"); assert l["bw"] == NORM and "M84" not in l["log"] and not l["err"], l["err"]
        assert l["p"]["acc"] == 20000 and ("RESTORE_GCODE_STATE NAME=OC_JUKEBOX" in l["log"]) == (k != "state")
        if k == "state":
            F("clear"); A("api/play?id=u-jingle_bells", ""); assert "is printing" in idle()["error"] and not F("log")["log"]
        F("set?state=standby")
    print("ok guards")
    # import / export / edit / delete
    c, r = A("api/import", "\ufeffScala:d=8,o=5,b=120:c,d,e,\r\nf,g\r\nRotta:d=4,o=5,b=100:c,z\nScala:d=8,o=5,b=120:c6\n"); assert r["added"] == ["u-scala", "u-scala_2"] and len(r["errors"]) == 1, r
    assert A("api/export?id=u-scala")[1].strip() == "Scala:d=8,o=5,b=120:c,d,e,f,g"; allx = A("api/export")[1]; assert len(allx.strip().split("\n")) == 11
    assert A("api/save?id=u-scala", "S2:d=4,o=5,b=90:c")[0] == 200 and A("api/save?id=b-x", "x")[0] == 400 and A("api/save?id=u-scala", "bad")[0] == 400
    for bad in ("u-../../settings", "b-x", "u-none"): assert A("api/delete?id=" + bad, "")[0] in (400, 404)
    assert A("api/delete?id=u-scala_2", "")[0] == 200 and A("api/import", "")[0] == 400 and A("api/import", "::")[1]["errors"]
    r = A("api/import", allx)[1]; assert len(r["added"]) == 11 and not r["errors"]
    assert A("api/play?id=u-jingle_bells", "", False)[0] == 403; print("ok import/export/edit/delete/csrf")
    s = A("api/settings", "x_max=999&accel=nan&tempo=130&home=0")[1]; assert s["x_max"] == 245 and s["accel"] == 8000 and s["tempo"] == 130 and s["home"] == 0
    # player killed, then daemon and player killed: bandwidth restored
    kids = lambda: [int(x) for x in subprocess.run(["pgrep", "-P", str(d.pid)], capture_output=True, text=True).stdout.split()]
    A("api/play?id=u-jingle_bells", ""); wait("playing"); assert F("log")["bw"]["x"] == 50; os.kill(kids()[0], 9); time.sleep(1.5); assert F("log")["bw"] == NORM and F("log")["p"]["acc"] == 20000 and "crashed" in A("api/state")[1]["error"]
    A("api/play?id=u-jingle_bells", ""); wait("playing"); k = kids(); d.kill(); [os.kill(x, 9) for x in k]; d.wait(); assert F("log")["bw"]["z"] == 50
    d = subprocess.Popen(sys.argv[1:] + ["--dir", R, "--port", "18794"], env=env); time.sleep(2); assert F("log")["bw"] == NORM and F("log")["p"]["acc"] == 20000 and not os.path.exists("/tmp/oc-jukebox.restore"); print("ok kill -9")
    # daemon killed while playing: limits restored
    F("set?homed=xyz"); F("set?x=130"); F("set?z=80"); F("clear"); A("api/play?id=u-jingle_bells&repeat=all", ""); wait("playing"); assert "G28" not in F("log")["log"] and "G1 Z80.00 F600" in F("log")["log"]
    if os.path.exists("/proc/%d/status" % d.pid): print([x.strip() for x in open("/proc/%d/status" % d.pid) if x.startswith(("VmRSS", "RssAnon"))])
    d.terminate(); assert d.wait(10) == 0; A2 = os.listdir(W + "/songs"); os.remove(W + "/songs/deck_the_halls.rtttl"); open(W + "/songs/jingle_bells.rtttl", "w").write("Mia:d=4,o=5,b=100:c"); d = subprocess.Popen(sys.argv[1:] + ["--dir", R, "--port", "18794"], env=env); time.sleep(1.5); assert len(os.listdir(W + "/songs")) == len(A2) - 1 and open(W + "/songs/jingle_bells.rtttl").read().startswith("Mia"); print("ok seed once"); d.terminate(); d.wait(10); orig = open(R + "/songs/astro_del_ciel.rtttl").read(); open(W + "/songs/astro_del_ciel.rtttl", "w").write(":".join(orig.split(":")[:3]) + "\n"); open(W + "/included.txt", "w").write("".join(x + "\n" for x in os.listdir(R + "/songs"))); d = subprocess.Popen(sys.argv[1:] + ["--dir", R, "--port", "18794"], env=env); time.sleep(1.5); assert open(W + "/songs/astro_del_ciel.rtttl").read() == orig and open(W + "/songs/jingle_bells.rtttl").read().startswith("Mia") and not os.path.exists(W + "/songs/deck_the_halls.rtttl"); print("ok upgrade from 1.1.0"); assert F("log")["p"]["acc"] == 20000; print("ok shutdown\nALL TESTS PASSED")
finally:
    d.kill(); fake.kill()
