#!/usr/bin/env python3
"""PulseGuard chaos test: proves alarms survive component crashes.

Run against a live system:  python3 scripts/chaos_test.py [http://host:8080]
Exit code 0 = all checks passed.
"""
import json, sys, time, urllib.request

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8080"

def state(retry=40):
    for _ in range(retry):
        try:
            return json.load(urllib.request.urlopen(BASE + "/api/state", timeout=1))
        except Exception:
            time.sleep(0.25)
    raise SystemExit("display never came back")

def ctl(q):
    try:
        urllib.request.urlopen(urllib.request.Request(BASE + "/api/ctl?" + q, method="POST"), timeout=1).read()
    except Exception:
        pass

def wait_for(pred, timeout, what):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s = state()
        if pred(s):
            return s, time.time() - t0
        time.sleep(0.2)
    raise AssertionError("timeout waiting for " + what)

results = []
def check(name, ok, detail=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (" - " + detail if detail else ""))

ctl("scenario=normal")
s0, _ = wait_for(lambda s: not s["alarms"]["active"] and s["vitals"]["hr"], 30, "quiet baseline")
check("baseline: no alarms, HR plausible", not s0["alarms"]["active"] and 60 < (s0["vitals"]["hr"] or 0) < 85,
      f"HR {s0['vitals']['hr']}, SpO2 {s0['vitals']['spo2']}")

# 1. Headline drill: kill the display AND start a desaturation while it is down.
core_pid = s0["core"]["pid"]; disp_pid = s0["display_pid"]; ev0 = len(s0["events"])
t_kill = s0["now_ms"]
ctl("kill=display&inject=desaturation&hold=6000")
time.sleep(0.4)
down = True
try:
    urllib.request.urlopen(BASE + "/api/state", timeout=0.3)
    down = False
except Exception:
    pass
s1, dt = wait_for(lambda s: s["display_pid"] != disp_pid and "SpO2 LOW" in s["alarms"]["active"], 30, "SpO2 alarm after display restart")
raised = [e for e in s1["events"] if e["raised"] and e["name"] == "SpO2 LOW" and e["t_ms"] > t_kill]
disp = next(p for p in s1["procs"] if p["name"] == "pg_display")
gap = [h for h in disp["hist"] if h[0] >= t_kill]
down_ms = (gap[1][0] - gap[0][0]) if len(gap) >= 2 else None
during = [e for e in raised if down_ms and e["t_ms"] <= gap[1][0]]
check("display was really dead (HTTP refused)", down)
check("display restarted by supervisor", s1["display_pid"] != disp_pid, f"pid {disp_pid} -> {s1['display_pid']}, down {down_ms:.0f} ms" if down_ms else "")
check("alarm core never restarted", s1["core"]["pid"] == core_pid, f"core pid {core_pid}")
check("SpO2 LOW alarm raised by core", bool(raised), f"eval latency {raised[0]['lat_us']} us" if raised else "")
check("alarm raised WHILE the display was dead", bool(during), f"display down {down_ms/1000:.1f} s")

ctl("scenario=normal")
wait_for(lambda s: not s["alarms"]["active"], 40, "alarms to clear")

# 2. UI bug: NULL dereference inside the display.
d = state()["display_pid"]
ctl("crash=1")
s2, _ = wait_for(lambda s: s["display_pid"] != d, 15, "display restart after segfault")
check("display segfault contained", s2["core"]["pid"] == core_pid, f"display {d} -> {s2['display_pid']}")

# 3. Sensor process killed -> SENSOR SIGNAL LOST, then auto-recovery.
ctl("kill=sensor&hold=3000")
s3, _ = wait_for(lambda s: s["core"]["loss_detect_us"] > 0 and any(e["name"] == "SENSOR SIGNAL LOST" and e["raised"] and e["t_ms"] > s2["now_ms"] for e in s["events"]), 10, "sensor-loss alarm")
check("sensor loss detected", True, f"detect latency {s3['core']['loss_detect_us']/1000:.1f} ms (timeout 50 ms)")
s3b, _ = wait_for(lambda s: s["vitals"]["sensor_ok"] and "SENSOR SIGNAL LOST" not in s["alarms"]["active"], 10, "sensor recovery")
check("sensor restarted and signal restored", True)

# 4. Alarm core killed -> supervisor restarts it, state preserved, restart announced.
ev_before = len(s3b["events"]); trend_before = s3b["trend"]["count"]
ctl("kill=core")
s4, _ = wait_for(lambda s: s["core"]["pid"] != core_pid and s["core"]["pid"] != 0, 10, "core restart")
s4, _ = wait_for(lambda s: "ALARM CORE RESTARTED" in s["alarms"]["active"], 5, "restart advisory")
check("core restarted, boot count incremented", s4["core"]["boots"] >= 2, f"pid {core_pid} -> {s4['core']['pid']}")
check("trend history preserved across core restart", s4["trend"]["count"] >= trend_before)

# 5. Timing evidence (only meaningful on QNX).
c = state()["core"]
print(f"\ntiming: {c['ticks']} ticks, {c['misses']} deadline misses, worst jitter {c['jit_max_us']} us, "
      f"sample->core avg {c['lat_avg_us']:.0f} us, sample gaps {c['gaps']}")
print(f"\n{sum(results)}/{len(results)} checks passed")
sys.exit(0 if all(results) else 1)
