"""The page of the touchscreen: ticked songs, play, next, stop.   python3 test_happyscreen.py BINARY       (oc-jukebox)
                                                                  python3 test_happyscreen.py             (oc-tunneled-jukebox)"""
import json, os, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.dirname(HERE)
SBC, FAKE, bad = len(sys.argv) < 2, 17499, []
screen = {"agent": None, "ask": [], "answers": [], "links": 0}
board = {}; commands = []; api = {"new": True}


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "   %s" % (detail,)))
    if not ok: bad.append(name)


def wait(test, seconds=9):
    end = time.time() + seconds
    while time.time() < end and not test(): time.sleep(0.05)
    return test()


class Moon(BaseHTTPRequestHandler):
    """The websocket is here, the rest is asked to fake_moonraker.py. Also the API Server of the printer."""
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def out(self, body, code=200):
        body = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code); self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def frame(self):
        head = self.rfile.read(2); size = head[1] & 0x7F
        size = int.from_bytes(self.rfile.read(2), "big") if size == 126 else size
        mask = self.rfile.read(4); data = bytes(b ^ mask[k & 3] for k, b in enumerate(self.rfile.read(size)))
        return json.loads(data) if head[0] & 15 == 1 else self.frame()
    def tell(self, message):
        raw = json.dumps(message).encode()
        self.wfile.write(b"\x81" + (bytes([len(raw)]) if len(raw) < 126 else b"\x7e" + len(raw).to_bytes(2, "big")) + raw); self.wfile.flush()
    def do_GET(self):
        if self.path == "/websocket":
            self.send_response(101); self.end_headers(); self.close_connection = True
            screen["agent"] = self.frame()["params"]; screen["links"] += 1; me = screen["links"]
            self.tell({"jsonrpc": "2.0", "result": {"connection_id": 1}, "id": 1})
            while screen["links"] == me:
                if screen["ask"]:
                    self.tell(dict(screen["ask"].pop(0), jsonrpc="2.0", id=77)); screen["answers"].append(self.frame())
                time.sleep(0.02)
            return
        if self.path == "/api/status": return self.out({"mode": "tunneled"})
        if self.path.startswith("/api/data/"):
            k = self.path[10:]; return self.out({"key": k, "value": board[k]}) if k in board else self.out({}, 404)
        self.pass_on(None)
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        if self.path.startswith("/api/data/"): board[self.path[10:]] = body.decode(); return self.out({})
        if self.path == "/api/cmd/oc-happyscreen":
            commands.append(body.decode()); return self.out({"success": True, "stdout": "page"} if api["new"] else {"success": False, "stderr": "bad request"})
        self.pass_on(body)
    def pass_on(self, body):
        try:
            with urllib.request.urlopen(urllib.request.Request("http://127.0.0.1:%d%s" % (FAKE, self.path), body, {"Content-Type": "application/json"}), timeout=60) as r: self.out(r.read())
        except urllib.error.HTTPError as e: self.out(e.read(), e.code)


server = ThreadingHTTPServer(("127.0.0.1", 0), Moon); threading.Thread(target=server.serve_forever, daemon=True).start()
F, data = "http://127.0.0.1:%d" % server.server_port, tempfile.mkdtemp()
oc = data + "/opencreator"; os.makedirs(oc + "/bridge/cmd"); os.makedirs(data + "/data")
with open(oc + "/bridge/cmd/oc-happyscreen", "w") as f: f.write('#!/bin/sh\necho "$*" >> %s/pages\necho page\n' % data)
os.chmod(oc + "/bridge/cmd/oc-happyscreen", 0o755)
with open(data + "/config.json", "w") as f: json.dump({"creator_ip": "127.0.0.1"}, f)
fake = subprocess.Popen([sys.executable, HERE + "/fake_moonraker.py", str(FAKE), "10"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
ENV = dict(os.environ, OC_DIR=oc, OC_JUKEBOX_DATA=data + "/data", OC_MOONRAKER_URL=F, OC_CONFIG_FILE=data + "/config.json", OC_JUKEBOX_FRESH="0.1",
           OC_PRINTER_API_PORT=str(server.server_port), PYTHONDONTWRITEBYTECODE="1")
ME = [sys.executable, ROOT + "/app/jukebox.py"] if SBC else sys.argv[1:]
service = subprocess.Popen(ME + ["--dir", ROOT, "--port", "18897"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=ENV)


def pages():
    if SBC: return ["--own %s %s" % next(iter(json.loads(c).items())) for c in commands]
    try:
        with open(data + "/pages") as f: return f.read().split("\n")[:-1]
    except OSError: return []


def call(path, body=None):
    r = urllib.request.Request("http://127.0.0.1:18897/api/" + path, None if body is None else body if isinstance(body, bytes) else json.dumps(body).encode(), {"X-OC-Jukebox": "1"})
    try:
        with urllib.request.urlopen(r, timeout=20) as x: return x.status, json.load(x)
    except urllib.error.HTTPError as e: return e.code, json.load(e)
    except OSError: return 0, {}


def touch(method, **params):
    count = len(screen["answers"]); screen["ask"].append({"method": method, "params": params})
    wait(lambda: len(screen["answers"]) > count); return screen["answers"][-1]


def state(): return touch("state")["result"]
def line(text, seconds=20): return wait(lambda: text in state()["line"]["text"], seconds)
def klipper(path):
    with urllib.request.urlopen("http://127.0.0.1:%d/%s" % (FAKE, path), timeout=5) as r: return json.load(r)


try:
    check("starts", wait(lambda: call("screen")[0] == 200, 20))
    songs = [s["id"] for s in call("songs")[1]["songs"]]
    got = call("screen")[1]
    check("off until it is wanted", not got["on"] and got["items"] == [] and not pages() and screen["agent"] is None, got)
    check("what can be ticked: names of the songs", [p["id"] for p in got["parts"]] == ["stop", "next"] + songs and got["parts"][2]["text"][:1].isupper() and "_" not in got["parts"][2]["text"], got)
    got = call("screen", {"on": True})[1]
    check("switched on: every song", got["items"] == ["stop", "next"] + songs and wait(lambda: pages() == ["--own install oc-jukebox"]), (got, pages()))
    check("signed up to Moonraker", wait(lambda: screen["agent"]) and screen["agent"]["client_name"] == "oc_jukebox")
    one, two = songs[0], songs[1]
    call("screen", {"items": ["stop", "next", one, two]})
    b = touch("buttons")["result"]
    check("only the ticked ones", [i["id"] for i in b["items"]] == ["stop", "next", one, two] and sorted(b["hidden"]) == ["next", "stop"] and b["line"]["text"] == "Tap a song", b)
    check("a song takes two taps, stop only one", all(i.get("confirm") for i in b["items"][2:]) and not any(i.get("confirm") for i in b["items"][:2]), b)
    check("nothing has moved so far", "G28" not in klipper("log")["log"])
    touch("tap", id=one)
    check("play", line("Playing: ") and "G28" in klipper("log")["log"] and wait(lambda: state()["hidden"] == []), state())
    now = call("state")[1]["song"]; touch("tap", id="next")
    check("next", wait(lambda: call("state")[1]["song"] != now, 20) and line("Playing: "), call("state"))
    r = touch("tap", id=two); check("one at a time", "already playing" in json.dumps(r) or line("already playing"), r)
    touch("tap", id="stop")
    check("stop", wait(lambda: call("state")[1]["state"] == "idle", 20) and line("Tap a song", 25) and sorted(state()["hidden"]) == ["next", "stop"], state())
    check("not ticked, not played", "error" in touch("tap", id=songs[2]) and call("state")[1]["state"] == "idle")
    klipper("set?state=printing"); touch("tap", id=one)
    check("never during a print, and it says why", line("is printing") and call("state")[1]["state"] == "idle", state())
    klipper("set?state=standby")
    rev = state()["rev"]
    text = next(s["rtttl"] for s in call("songs")[1]["songs"] if s["id"] == one)
    check("another title is seen", call("save?id=" + one, ("Perché no" + text[text.index(":"):]).encode())[0] == 200 and state()["rev"] != rev
          and "Perché no" in [i["text"] for i in touch("buttons")["result"]["items"]], touch("buttons"))
    call("delete?id=" + two, b"")
    check("a deleted one goes away", [i["id"] for i in touch("buttons")["result"]["items"]] == ["stop", "next", one], touch("buttons"))
    check("wrong choices", [call("screen", x)[0] for x in ({}, {"items": ["u-zz"]}, {"items": ["stop", "stop"]}, {"on": 1})] == [400] * 4)
    call("screen", {"on": False}); links = screen["links"]
    check("switched off: page away, choice kept", wait(lambda: pages()[-1] == "--own remove oc-jukebox") and one in call("screen")[1]["items"], pages())
    screen["links"] += 1; time.sleep(3)
    check("and no agent any more", screen["links"] == links + 1)
    if SBC:
        check("one choice for the two machines", one in json.loads(board["oc-jukebox-screen"])["items"], board)
        api["new"] = False; call("screen", {"on": True})
        check("old API Server: it says so", wait(lambda: "Update api-server" in call("screen")[1]["note"]), call("screen"))
        commands.clear(); r = subprocess.run(ME + ["--uninstall"], env=ENV, stdout=subprocess.PIPE, text=True)
        check("uninstall takes the page away", commands == ['{"remove": "oc-jukebox"}'] and r.returncode == 0, (commands, r))
    service.terminate()
    check("ends when it is stopped", wait(lambda: service.poll() is not None, 10))
finally:
    service.kill(); fake.kill(); log = service.communicate()[0]
check("no errors in the log", "Sanitizer" not in log and "runtime error" not in log and "ERROR" not in log and "Traceback" not in log, log[-1500:])
print("ALL OK" if not bad else "FAILED: " + ", ".join(bad)); sys.exit(bool(bad))
