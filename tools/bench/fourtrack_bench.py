#!/usr/bin/env python3
"""4Track on the unit, without hands: does it start, and does the card keep up?

    tools/bench/fourtrack_bench.py [--host 192.168.3.85] [--song 90]

Drives the machine over REST on a scratch song (default 90, cleared before and after): a 20 s take, an
overdub round a loop, a bounce, a half-speed take, all four playing under web traffic, then a mixdown. It watches the
machine's own counters (S starved blocks, D dropped record frames, E card errors), the audio task's cost and
the unit's uptime (a crash shows as the uptime going backwards). Nothing is patched to the input, so the
takes hold whatever the input's noise floor is: this checks the plumbing, not the sound.

It switches the machine and drives the transport, and switches back at the end. It refuses to start while
the unit is recording.
"""
import argparse, json, re, sys, time, urllib.request, urllib.parse

ap = argparse.ArgumentParser()
ap.add_argument("--host", default="192.168.3.85")
ap.add_argument("--song", type=int, default=90)
a = ap.parse_args()
B = "http://" + a.host
fails = []


def get(path, timeout=8):
    with urllib.request.urlopen(B + path, timeout=timeout) as r:
        return r.read()


def post(path, body=None, timeout=8):
    data = json.dumps(body).encode() if body is not None else b""
    req = urllib.request.Request(B + path, data=data, method="POST", headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


def status():
    return json.loads(get("/status"))


def params(**kw):
    post("/remote/params", kw)


def v1():
    """the machine's own line: transport letters, playhead, four lengths, S D E"""
    s = status()
    m = re.match(r"(.)(.)(.) p(\d+) L(\d+)/(\d+)/(\d+)/(\d+) S(\d+) D(\d+) E(\d+)", s.get("v1", ""))
    if not m:
        return None, s
    g = m.groups()
    return dict(play=g[0] == "P", rec=g[1] == "R", wait=g[1] == "w", loop=g[2] == "L", pos=int(g[3]),
                len=[int(x) for x in g[4:8]], S=int(g[8]), D=int(g[9]), E=int(g[10])), s


def check(ok, what):
    print(("  ok    " if ok else "  FAIL  ") + what)
    if not ok:
        fails.append(what)


def watch(secs, tag):
    """let it run, reading the counters every 2 s; returns the last reading and the worst audio cost seen"""
    worst = 0
    last = None
    t0 = time.time()
    while time.time() - t0 < secs:
        time.sleep(2.0)
        last, s = v1()
        worst = max(worst, s.get("auspk", 0))
    print(f"        {tag}: {last}  audio peak {worst} us")
    return last, worst


def uptime():
    return json.loads(get("/sysinfo")).get("uptime", 0)


st = status()
if st.get("recording"):
    sys.exit("the unit is recording: not touching it")
was = st.get("machine")
up0 = uptime()
print(f"unit {a.host}: on {was}, up {up0:.0f} s. Switching to 4Track, scratch song {a.song}.")
post("/remote/machine?name=4Track")
time.sleep(4.0)
check(status().get("machine") == "4Track", "4Track started")
keep = json.loads(get("/remote/params"))
params(song=a.song, sync=False, click=0, mon=False, aloop=False, src=2, mix=False, spd=1, pit=0, bars=2)
time.sleep(1.5)
for k in range(4):
    params(sel=k, do="clear")
    time.sleep(0.6)
r, _ = v1()
check(r is not None and r["len"] == [0, 0, 0, 0], f"scratch song is empty ({r and r['len']})")

print("1. a 20 s take on track 1")
params(sel=0, do="rec")
r, pk1 = watch(20, "recording")
check(r and r["rec"] and r["play"], "recording and rolling")
params(do="rec"); time.sleep(0.5); params(do="play"); time.sleep(1.5)
r, _ = v1()
check(r and 18 * 44100 < r["len"][0] < 23 * 44100, f"track 1 is about 20 s ({r and r['len'][0] / 44100:.1f} s)")
check(r and r["S"] == 0 and r["D"] == 0 and r["E"] == 0, f"no starves, drops or card errors (S{r['S']} D{r['D']} E{r['E']})")

print("2. overdub track 2 round a two-bar loop, three passes")
params(do="home"); time.sleep(1.0)
params(do="loop"); time.sleep(0.5)
params(sel=1, do="rec")
r, pk2 = watch(13, "overdubbing")
check(r and r["loop"] and r["rec"], "looping and recording")
params(do="rec"); time.sleep(0.5); params(do="play"); time.sleep(1.5)
r, _ = v1()
check(r and 0 < r["len"][1] <= 4 * 44100 + 4096, f"track 2 stayed inside the loop ({r and r['len'][1] / 44100:.2f} s)")
check(r and r["S"] == 0 and r["D"] == 0 and r["E"] == 0, f"no starves, drops or card errors (S{r['S']} D{r['D']} E{r['E']})")
params(do="loop"); time.sleep(0.5)

print("3. bounce tracks 1+2 onto track 3 for 8 s")
params(do="home"); time.sleep(1.0)
params(sel=2, src=3, do="rec")
r, pk3 = watch(8, "bouncing")
params(do="rec"); time.sleep(0.5); params(do="play"); time.sleep(1.5)
r, _ = v1()
check(r and 6 * 44100 < r["len"][2] < 11 * 44100, f"track 3 is about 8 s ({r and r['len'][2] / 44100:.1f} s)")

print("4. a take at half speed on track 4: 6 s of time is 3 s of tape")
params(do="home"); time.sleep(1.0)
params(sel=3, src=2, spd=0, do="rec")
r, pk4 = watch(6, "half speed")
params(do="rec"); time.sleep(0.5); params(do="play"); time.sleep(1.5)
params(spd=1)
r, _ = v1()
check(r and 2.2 * 44100 < r["len"][3] < 4.5 * 44100, f"track 4 is about 3 s of tape ({r and r['len'][3] / 44100:.1f} s)")

print("4b. take that last take back")
params(do="undo"); time.sleep(3.0)
r, _ = v1()
check(r and r["len"][3] == 0 and r["E"] == 0, f"undo emptied track 4 again ({r and r['len'][3]} frames)")
params(sel=3, src=2, do="rec"); time.sleep(4.0); params(do="rec"); time.sleep(0.5); params(do="play"); time.sleep(1.5)

print("5. all four playing for 12 s under web traffic (status reads and screenshots)")
params(do="home"); time.sleep(1.0)
before, _ = v1()
params(do="play")
t0 = time.time(); n = 0; shots = 0; pk5 = 0
while time.time() - t0 < 12:
    s = status(); pk5 = max(pk5, s.get("auspk", 0)); n += 1
    if n % 12 == 0:
        try:
            get("/screenshot", timeout=15); shots += 1
        except Exception:
            pass
after, _ = v1()
params(do="play"); time.sleep(1.0)
print(f"        {n} status reads, {shots} screenshots, audio peak {pk5} us")
check(after and before and after["S"] == before["S"], f"no starved blocks under traffic ({after['S'] - before['S']} new)")
check(after and after["E"] == 0 and after["D"] == 0, "no drops or card errors")

print("6. mixdown: the whole song to a stereo take in usr/REC")
params(do="mix")
t0 = time.time(); seen = False
while time.time() - t0 < 60:
    time.sleep(1.0)
    if status().get("recording"): seen = True
    elif seen: break
time.sleep(12.0)        # a failed last write takes the card 10 s to give up on
res = json.loads(get("/bounce/state"))["last"]
check(seen, "the mixdown rolled")
check(res["write"] == 0 and res["finish"] == 0 and res["close"] == 0 and res["chunks"] > 0, f"the mixdown was saved ({res})")
names = sorted(f["name"] for f in json.loads(get("/files", timeout=60))["files"] if f["name"].startswith("BNC_"))
if seen and res["write"] == 0 and names:
    urllib.request.urlopen(urllib.request.Request(B + "/files?name=" + names[-1], method="DELETE"), timeout=15)

up1 = uptime()
check(up1 > up0, f"the unit did not restart (uptime {up0:.0f} -> {up1:.0f} s)")
print(f"audio task peaks (us; 1450 is the whole block): take {pk1}, overdub {pk2}, bounce {pk3}, half speed {pk4}, traffic {pk5}")

print("clearing the scratch song and going back")
for k in range(4):
    params(sel=k, do="clear")
    time.sleep(0.6)
back = {k: keep[k] for k in ("song", "sync", "click", "mon", "aloop", "src", "mix", "spd", "pit", "bars", "sel") if k in keep}
if back:
    post("/remote/params", back)
time.sleep(1.0)
if was and was != "4Track":
    post("/remote/machine?name=" + urllib.parse.quote(was))
print("RED: " + "; ".join(fails) if fails else "GREEN")
sys.exit(1 if fails else 0)
