#!/usr/bin/env python3
"""PulseGuard chaos test: proves alarms survive component crashes.

Run against a live system:  python3 scripts/chaos_test.py [http://host:8080]
Exit code 0 = all checks passed.
"""
import json, sys, time, urllib.error, urllib.request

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
        req = urllib.request.Request(
            BASE + "/api/ctl?" + q,
            method="POST",
            headers={"X-PG-Ctl": "1"},
        )
        urllib.request.urlopen(req, timeout=1).read()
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
s0, _ = wait_for(
    lambda s: not s["alarms"]["active"] and (s["vitals"]["hr"] or 0) > 0,
    30,
    "quiet baseline",
)
check("baseline: no alarms, HR plausible",
      not s0["alarms"]["active"] and 60 < (s0["vitals"]["hr"] or 0) < 85,
      f"HR {s0['vitals']['hr']}, SpO2 {s0['vitals']['spo2']}")

# 1. Headline drill: kill the display AND start a desaturation while it is down.
core_pid = s0["core"]["pid"]; disp_pid = s0["display_pid"]
t_kill = s0["now_ms"]
ctl("kill=display&inject=desaturation&hold=6000")
time.sleep(0.4)
down = True
try:
    urllib.request.urlopen(BASE + "/api/state", timeout=0.3)
    down = False
except Exception:
    pass
s1, dt = wait_for(
    lambda s: s["display_pid"] != disp_pid and "SpO2 LOW" in s["alarms"]["active"],
    30,
    "SpO2 alarm after display restart",
)
raised = [e for e in s1["events"] if e["raised"] and e["name"] == "SpO2 LOW" and e["t_ms"] > t_kill]
disp = next(p for p in s1["procs"] if p["name"] == "pg_display")
gap = [h for h in disp["hist"] if h[0] >= t_kill]
down_ms = (gap[1][0] - gap[0][0]) if len(gap) >= 2 else None
during = [e for e in raised if down_ms is not None and e["t_ms"] <= gap[1][0]]
check("display was really dead (HTTP refused)", down)
check("display restarted by supervisor", s1["display_pid"] != disp_pid,
      f"pid {disp_pid} -> {s1['display_pid']}, down {down_ms:.0f} ms" if down_ms is not None else "")
check("alarm core never restarted", s1["core"]["pid"] == core_pid, f"core pid {core_pid}")
check("SpO2 LOW alarm raised by core", bool(raised), f"eval latency {raised[0]['lat_us']} us" if raised else "")
check("alarm raised WHILE the display was dead", bool(during),
      f"display down {down_ms/1000:.1f} s" if down_ms is not None else "no gap history")

ctl("scenario=normal")
wait_for(lambda s: not s["alarms"]["active"], 40, "alarms to clear")

# 2. UI bug: SIGSEGV inside the display.
d = state()["display_pid"]
ctl("crash=1")
s2, _ = wait_for(lambda s: s["display_pid"] != d, 15, "display restart after segfault")
check("display segfault contained", s2["core"]["pid"] == core_pid, f"display {d} -> {s2['display_pid']}")

# 3. Sensor process killed -> SENSOR SIGNAL LOST, then auto-recovery.
ctl("kill=sensor&hold=3000")
s3, _ = wait_for(
    lambda s: s["core"]["loss_detect_us"] > 0 and any(
        e["name"] == "SENSOR SIGNAL LOST" and e["raised"] and e["t_ms"] > s2["now_ms"]
        for e in s["events"]
    ),
    10,
    "sensor-loss alarm",
)
check("sensor loss detected", True, f"detect latency {s3['core']['loss_detect_us']/1000:.1f} ms (timeout 50 ms)")
s3b, _ = wait_for(
    lambda s: s["vitals"]["sensor_ok"] and "SENSOR SIGNAL LOST" not in s["alarms"]["active"],
    10,
    "sensor recovery",
)
check("sensor restarted and signal restored", True)

# 4. Alarm core killed (even with hold=30000) -> supervisor restarts immediately, state preserved.
trend_before = s3b["trend"]["count"]
t_core_kill = time.time()
ctl("kill=core&hold=30000")
s4, dt_core = wait_for(lambda s: s["core"]["pid"] != core_pid and s["core"]["pid"] != 0, 5, "core restart")
s4, _ = wait_for(lambda s: "ALARM CORE RESTARTED" in s["alarms"]["active"], 5, "restart advisory")
check("core restarted immediately (hold ignored) and boot incremented",
      s4["core"]["boots"] >= 2 and (time.time() - t_core_kill) < 5.0,
      f"pid {core_pid} -> {s4['core']['pid']} in {dt_core:.2f} s")
check("trend history preserved across core restart", s4["trend"]["count"] >= trend_before)

# 5. ASYSTOLE survives core restart & asystole -> normal has no false SpO2 CRITICAL.
core_pid2 = s4["core"]["pid"]
ctl("scenario=asystole")
wait_for(lambda s: "ASYSTOLE" in s["alarms"]["active"], 10, "initial ASYSTOLE alarm")
ctl("kill=core")
s5, _ = wait_for(
    lambda s: s["core"]["pid"] != core_pid2 and "ASYSTOLE" in s["alarms"]["active"],
    12,
    "ASYSTOLE re-raised after core restart",
)
check("ASYSTOLE re-raised after core restart",
      s5["vitals"]["hr"] == 0,
      f"core pid {core_pid2} -> {s5['core']['pid']}, HR {s5['vitals']['hr']}")

ctl("scenario=normal")
s6, _ = wait_for(
    lambda s: "ASYSTOLE" not in s["alarms"]["active"] and (s["vitals"]["hr"] or 0) > 55,
    10,
    "normal recovery after asystole",
)
check("asystole -> normal recovery has no false SpO2 CRITICAL",
      "SpO2 CRITICAL" not in s6["alarms"]["active"] and (s6["vitals"]["spo2"] or 0) >= 90,
      f"HR {s6['vitals']['hr']}, SpO2 {s6['vitals']['spo2']}")

# 6. HTTP protocol & CSRF protection checks.
csrf_code = None
try:
    urllib.request.urlopen(urllib.request.Request(BASE + "/api/ctl?scenario=normal", method="POST"), timeout=1)
    csrf_code = 200
except urllib.error.HTTPError as e:
    csrf_code = e.code
check("CSRF guard rejects POST /api/ctl without X-PG-Ctl header", csrf_code == 403, f"HTTP {csrf_code}")

head_req = urllib.request.Request(BASE + "/api/state", method="HEAD")
with urllib.request.urlopen(head_req, timeout=1) as resp:
    head_body = resp.read()
    head_ok = resp.status == 200 and len(head_body) == 0
check("HEAD /api/state returns empty body", head_ok, f"{len(head_body)} bytes")

# 7. Timing evidence (only meaningful on QNX).
c = state()["core"]
print(f"\ntiming: {c['ticks']} ticks, {c['misses']} deadline misses, worst jitter {c['jit_max_us']} us, "
      f"sample->core avg {c['lat_avg_us']:.0f} us, sample gaps {c['gaps']}")
print(f"\n{sum(results)}/{len(results)} checks passed")
sys.exit(0 if all(results) else 1)
