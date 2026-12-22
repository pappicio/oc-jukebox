"""python3 test/run_tests.py <binary...>   (e.g. test/jb, or: qemu-mipsel-static test/ju-mips)"""
import json, math, os, shutil, subprocess, sys, time, urllib.request, urllib.error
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
def expect(r):
    n, h, v = r.split(":"); h = dict(x.split("=") for x in h.split(",")); o = []
    for x in v.strip().split(","):
        dot = "." in x; x = x.replace(".", ""); i = 0
        while x[i].isdigit(): i += 1
        dur = 4 / int(x[:i] or h["d"]) * (1.5 if dot else 1); c = x[i]; rest = x[i + 1:]; sh = rest.startswith("#"); oc = rest.lstrip("#") or h["o"]
        o.append((0 if c == "p" else 440 * 2 ** ((12 * (int(oc) + 1) + SEM[c] + sh - 69) / 12), dur * 60 / int(h["b"])))
    return o
try:
    songs = A("api/songs")[1]["songs"]; assert len(songs) == 6, songs
    for s in songs:
        F("clear"); assert A("api/play?id=" + s["id"], "")[0] == 200; st = idle(); assert not st["error"], st; l = F("log"); assert not l["err"], l["err"][:3]
        exp = expect(s["rtttl"]); got = l["notes"]; i = 0
        for f, t in exp:                                  # moves of one note add up to its length and pitch
            tot = 0
            while i < len(got) and tot < t - .004:
                assert abs(got[i][0] - f) < .5, (s["id"], i, got[i], f); tot += got[i][1]; i += 1
            assert abs(tot - t) < .006, (s["id"], tot, t)
        assert i == len(got); assert l["log"][0] == "G28" and "G1 Z60.00 F600" in l["log"] and l["p"]["acc"] == 20000 and l["p"]["mcr"] == .5
        beats = sum(t for _, t in exp) * int(s["rtttl"].split("b=")[1].split(":")[0]) / 60
        print("ok", s["id"], len(exp), "notes", round(sum(t for _, t in exp), 1), "s", round(beats, 2), "beats", "vmax", round(max(f for f, _ in exp) * .202))
    # stop, next, repeat, double play
    A("api/play?id=u-jingle_bells&repeat=one", ""); wait("playing"); assert A("api/play?id=u-jingle_bells", "")[0] == 409; time.sleep(3)
    assert A("api/state")[1]["loop"] >= 1; A("api/next", ""); time.sleep(.6); assert A("api/state")[1]["song"] == "u-joy_to_the_world"
    A("api/stop", ""); s = idle(10); assert not s["error"]; assert F("log")["p"]["acc"] == 20000; print("ok repeat/next/stop")
    # a print starts, somebody moves the head, motors off, already printing, busy
    for k, v, msg in (("state", "printing", "print started"), ("x", "290", "moved the head"), ("homed", "", "turned off")):
        A("api/play?id=u-jingle_bells&repeat=one", ""); wait("playing"); F("clear"); F("set?%s=%s" % (k, v)); s = idle(10); assert msg in s["error"], s
        l = F("log"); assert l["p"]["acc"] == 20000 and ("RESTORE_GCODE_STATE NAME=OC_JUKEBOX" in l["log"]) == (k != "state")
        if k == "state":
            F("clear"); A("api/play?id=u-jingle_bells", ""); assert "is printing" in idle()["error"] and not F("log")["log"]
        F("set?state=standby")
    print("ok guards")
    # import / export / edit / delete
    c, r = A("api/import", "\ufeffScala:d=8,o=5,b=120:c,d,e,\r\nf,g\r\nRotta:d=4,o=5,b=100:c,z\nScala:d=8,o=5,b=120:c6\n"); assert r["added"] == ["u-scala", "u-scala_2"] and len(r["errors"]) == 1, r
    assert A("api/export?id=u-scala")[1].strip() == "Scala:d=8,o=5,b=120:c,d,e,f,g"; allx = A("api/export")[1]; assert len(allx.strip().split("\n")) == 8
    assert A("api/save?id=u-scala", "S2:d=4,o=5,b=90:c")[0] == 200 and A("api/save?id=b-x", "x")[0] == 400 and A("api/save?id=u-scala", "bad")[0] == 400
    for bad in ("u-../../settings", "b-x", "u-none"): assert A("api/delete?id=" + bad, "")[0] in (400, 404)
    assert A("api/delete?id=u-scala_2", "")[0] == 200 and A("api/import", "")[0] == 400 and A("api/import", "::")[1]["errors"]
    r = A("api/import", allx)[1]; assert len(r["added"]) == 8 and not r["errors"]
    assert A("api/play?id=u-jingle_bells", "", False)[0] == 403; print("ok import/export/edit/delete/csrf")
    s = A("api/settings", "x_max=999&accel=nan&tempo=130&home=0")[1]; assert s["x_max"] == 245 and s["accel"] == 8000 and s["tempo"] == 130 and s["home"] == 0
    # daemon killed while playing: limits restored
    F("set?homed=xyz"); F("set?x=130"); F("set?z=80"); F("clear"); A("api/play?id=u-jingle_bells&repeat=all", ""); wait("playing"); assert "G28" not in F("log")["log"] and "G1 Z80.00 F600" in F("log")["log"]
    if os.path.exists("/proc/%d/status" % d.pid): print([x.strip() for x in open("/proc/%d/status" % d.pid) if x.startswith(("VmRSS", "RssAnon"))])
    d.terminate(); assert d.wait(10) == 0; A2 = os.listdir(W + "/songs"); os.remove(W + "/songs/deck_the_halls.rtttl"); open(W + "/songs/jingle_bells.rtttl", "w").write("Mia:d=4,o=5,b=100:c"); d = subprocess.Popen(sys.argv[1:] + ["--dir", R, "--port", "18794"], env=env); time.sleep(1.5); assert len(os.listdir(W + "/songs")) == len(A2) - 1 and open(W + "/songs/jingle_bells.rtttl").read().startswith("Mia"); print("ok seed once"); assert F("log")["p"]["acc"] == 20000; print("ok shutdown\nALL TESTS PASSED")
finally:
    d.kill(); fake.kill()
