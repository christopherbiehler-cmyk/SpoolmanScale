#!/usr/bin/env python3
"""Device tests of the local inventory (P6) against the test build.

Subcommands:
  c1  endurance run and budgets (400 spools, 1000 weighings, restart, export/import)
  c2  power failure series with a Shelly plug (local API)
  c3  forced error codes (LS-04, LS-05, LS-06, LS-11, LS-18, LS-20)

Writes a Markdown report for the pull request (--out, default stdout).
Standard library only. Needs the test build (LOCAL_TEST_ROUTES), the web
interface switched on and maintenance access (GATE_MAINT).
"""
import argparse
import json
import random
import statistics
import sys
import time
import urllib.error
import urllib.request
import uuid

HTTP_TIMEOUT = 15.0
POLL_S = 0.1


class Device:
    def __init__(self, base, timeout=HTTP_TIMEOUT):
        self.base = base.rstrip("/")
        self.timeout = timeout
        self.opener = urllib.request.build_opener()

    def request(self, method, path, body=None, headers=None, timeout=None):
        url = self.base + path
        data = None
        hdr = dict(headers or {})
        if body is not None:
            if isinstance(body, str):
                body = body.encode("utf-8")
            data = body
        req = urllib.request.Request(url, data=data, method=method, headers=hdr)
        try:
            with self.opener.open(req, timeout=timeout or self.timeout) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()
        except (urllib.error.URLError, OSError, ValueError) as e:
            return 0, str(e).encode()

    def get_json(self, path):
        st, body = self.request("GET", path)
        try:
            return st, json.loads(body.decode("utf-8"))
        except Exception:
            return st, None

    def post(self, path, body=""):
        return self.request("POST", path, body.encode("utf-8") if isinstance(body, str) else body,
                            {"Content-Type": "text/plain"})

    def post_json(self, path, obj):
        st, body = self.post(path, json.dumps(obj))
        try:
            return st, json.loads(body.decode("utf-8"))
        except Exception:
            return st, None

    def upload(self, path, field, filename, data, timeout=60.0):
        boundary = "----ls" + uuid.uuid4().hex
        pre = ("--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
               "Content-Type: application/json\r\n\r\n" % (boundary, field, filename)).encode()
        post = ("\r\n--%s--\r\n" % boundary).encode()
        body = pre + data + post
        st, resp = self.request("POST", path, body,
                                {"Content-Type": "multipart/form-data; boundary=" + boundary},
                                timeout=timeout)
        try:
            return st, json.loads(resp.decode("utf-8"))
        except Exception:
            return st, None

    def status(self):
        st, d = self.get_json("/api/local/test/status")
        return d if st == 200 else None

    def reachable(self):
        try:
            st, _ = self.request("GET", "/api/local/test/status", timeout=3.0)
            return st != 0
        except Exception:
            return False


def wait_until(fn, timeout, sleep=POLL_S):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        v = fn()
        if v:
            return v
        time.sleep(sleep)
    return None


def wait_ready(dev, timeout=90.0):
    def ok():
        s = dev.status()
        if s and s.get("inited") and not s.get("loading") and not s.get("importing"):
            return s
        return None
    return wait_until(ok, timeout)


def mark(ok, detail=""):
    return ("grün" if ok else "rot") + ((" (" + detail + ")") if detail else "")


# ---------------------------------------------------------------- C1

def cmd_c1(args):
    dev = Device(args.base)
    lines = ["# C1 Dauerlauf und Budgets", "",
             "Basis: %s" % args.base, "Datum: %s" % time.strftime("%Y-%m-%d %H:%M:%S"), ""]
    s = dev.status()
    if not s:
        print("device not reachable or test build missing", file=sys.stderr)
        return 2

    # N-03: a stand is written in a calm moment, which includes 10 s without
    # display activity. Right after a boot that quiet time has not passed yet;
    # wait for it so the first burst of changes can rotate the journal.
    up_ms = int(s.get("uptime_ms", 0))
    if up_ms < 16000:
        time.sleep((16000 - up_ms) / 1000.0)

    # Fresh inventory
    dev.post("/api/local/test/new")
    time.sleep(1.5)
    s = wait_ready(dev, 60)
    if not s:
        print("new inventory did not become ready", file=sys.stderr)
        return 2
    base_heap = s.get("heap_free", 0)
    base_psram = s.get("psram_free", 0)
    psram_size = s.get("psram_size", 0)

    # Vendor + filament
    st, v = dev.post_json("/api/v1/vendor", {"name": "TestVendor", "empty_spool_weight": 200})
    vendor_id = v.get("id") if isinstance(v, dict) else None
    st2, f = dev.post_json("/api/v1/filament", {
        "name": "Test PLA", "material": "PLA", "vendor_id": vendor_id, "density": 1.24,
        "diameter": 1.75, "weight": 1000, "spool_weight": 200, "color_hex": "336699"})
    filament_id = f.get("id") if isinstance(f, dict) else None
    if not vendor_id or not filament_id:
        print("vendor/filament creation failed: %s %s" % (v, f), file=sys.stderr)
        return 2

    # 400 active spools
    t0 = time.monotonic()
    ids = []
    for i in range(400):
        st, sp = dev.post_json("/api/v1/spool", {
            "filament_id": filament_id, "initial_weight": 1000, "remaining_weight": 1000,
            "spool_weight": 200, "location": "Lager %d" % (i % 8)})
        if st not in (200, 201) or not isinstance(sp, dict):
            print("spool %d failed: HTTP %s %s" % (i + 1, st, sp), file=sys.stderr)
            return 2
        ids.append(sp["id"])
    create_s = time.monotonic() - t0

    # 1000 random weighings (PATCH remaining_weight)
    expected = {}
    rnd = random.Random(1234)
    weigh_ms = []
    t0 = time.monotonic()
    for i in range(1000):
        sid = rnd.choice(ids)
        w = rnd.randint(0, 1000)
        ta = time.monotonic()
        st, _ = dev.request("PATCH", "/api/v1/spool/%d" % sid,
                            json.dumps({"remaining_weight": w}).encode(),
                            {"Content-Type": "text/plain"})
        weigh_ms.append((time.monotonic() - ta) * 1000.0)
        if st != 200:
            print("weighing %d failed: HTTP %s" % (i + 1, st), file=sys.stderr)
        expected[sid] = w
    weigh_s = time.monotonic() - t0

    # Tag answer time, measured separately without a running stand (a) and
    # while a stand is being written (b). The scan must not wait for the
    # stand; the stand may pause.
    uid = "04:AA:BB:CC:DD:EE:01"
    dev.post_json("/api/v1/spool/%d/tag" % ids[0], {"uid": uid, "format": "ntag"})

    def wait_stand_idle(timeout=120.0):
        return wait_until(lambda: (lambda s: bool(s and s.get("inited") and not s.get("loading")
                           and not s.get("writing") and not s.get("dirty")))(dev.status()),
                          timeout, 0.2)

    def tag_scans(count=100):
        vals = []
        for _ in range(count):
            ta = time.monotonic()
            dev.request("POST", "/api/v1/tag/scan",
                        json.dumps({"uid": "04AABBCCDDEE01"}).encode(),
                        {"Content-Type": "text/plain"})
            vals.append((time.monotonic() - ta) * 1000.0)
        return statistics.mean(vals)

    wait_stand_idle()
    scan_avg_a = tag_scans(100)
    dev.post("/api/local/test/state")
    writing_started = wait_until(lambda: bool((dev.status() or {}).get("writing")), 5.0, 0.02)
    scan_avg_b = tag_scans(100)
    writing_still = bool((dev.status() or {}).get("writing"))
    wait_stand_idle()
    scan_avg = scan_avg_a

    s_mid = dev.status() or {}
    heap_used = base_heap - s_mid.get("heap_free", base_heap)
    heap_min = s_mid.get("heap_min", 0)
    psram_used = (psram_size - s_mid.get("psram_free", psram_size)) if psram_size else -1
    psram_total_used = psram_size - s_mid.get("psram_free", psram_size) if psram_size else -1

    # Restart via API, measure start time and compare everything
    dev.post("/api/restart")
    time.sleep(1.0)
    t0 = time.monotonic()
    wait_until(dev.reachable, 60, 0.2)
    s_after = wait_ready(dev, 90)
    start_s = time.monotonic() - t0
    mismatch = 0
    if s_after:
        st, lst = dev.get_json("/api/v1/spool?allow_archived=false")
        if st == 200 and isinstance(lst, list):
            got = {sp["id"]: sp.get("remaining_weight") for sp in lst}
            if len(got) != 400:
                mismatch += 1
            for sid, w in expected.items():
                g = got.get(sid)
                if g is None or abs(float(g) - w) > 0.5:
                    mismatch += 1
        else:
            mismatch += 1

    # Stand duration
    dev.post("/api/local/test/state")
    t0 = time.monotonic()
    stand_s = -1.0
    end = time.monotonic() + 60
    started = False
    while time.monotonic() < end:
        stt = dev.status() or {}
        if stt.get("writing"):
            started = True
        if started and not stt.get("writing") and stt.get("stand_seq", 0) >= stt.get("seq", 0):
            stand_s = time.monotonic() - t0
            break
        if not started and not stt.get("dirty") and stt.get("stand_seq", 0) >= stt.get("seq", 0):
            # already written before the poll saw it
            stand_s = time.monotonic() - t0
            break
        time.sleep(0.05)

    # Export, clear, import, compare
    st, exp = dev.request("GET", "/api/local/test/export", timeout=60)
    export_ok = False
    exported = None
    try:
        exported = json.loads(exp.decode("utf-8"))
        export_ok = (st == 200 and isinstance(exported.get("spools"), list) and
                     len(exported["spools"]) == 400)
    except Exception:
        export_ok = False
    dev.post("/api/local/test/new")
    time.sleep(1.5)
    wait_ready(dev, 60)

    def idle_ready():
        s2 = dev.status()
        return bool(s2 and s2.get("inited") and not s2.get("loading") and
                    not s2.get("writing") and not s2.get("dirty") and
                    not s2.get("importing"))

    wait_until(idle_ready, 90, 0.2)
    st_imp, imp = (0, None)
    backup_bytes = exp
    if export_ok:
        base_sp = exported["spools"][0]
        arch = []
        for i in range(2000):
            sp = json.loads(json.dumps(base_sp))
            sp["id"] = 100000 + i
            sp["archived"] = True
            ext = dict(sp.get("extra") or {})
            ext["ss_key"] = "AR%06d" % (i + 1)
            sp["extra"] = ext
            arch.append(sp)
        backup = dict(exported)
        backup["archive"] = arch
        backup_bytes = json.dumps(backup).encode("utf-8")
        st_imp, imp = dev.upload("/api/local/test/import", "file", "backup.json", backup_bytes,
                                 timeout=600.0)
        if st_imp != 200:
            print("import upload failed: HTTP %s %s" % (st_imp, imp), file=sys.stderr)
        wait_until(lambda: not (dev.status() or {}).get("importing", True), 120, 0.2)
        wait_ready(dev, 60)
    import_ok = False
    archive_ok = False
    archive_count = 0
    ls18_ok = False
    restore_ok = False
    if export_ok and st_imp == 200:
        st, lst = dev.get_json("/api/v1/spool?allow_archived=true")
        if st == 200 and isinstance(lst, list) and len(lst) == 400:
            got = {sp["id"]: sp.get("remaining_weight") for sp in lst}
            want = {sp["id"]: sp.get("remaining_weight") for sp in exported["spools"]}
            import_ok = got == want
        s_imp_status = dev.status() or {}
        archive_count = s_imp_status.get("archive", 0)
        archive_ok = archive_count == 2000
        # Like the display's archive call: weight 0 plus archived true. A full
        # archive must answer 422 LS-18 and leave the weight untouched.
        st_b18, sp_b18 = dev.get_json("/api/v1/spool/%d" % ids[0])
        before18 = sp_b18.get("remaining_weight") if (st_b18 == 200 and isinstance(sp_b18, dict)) else None
        st18, b18 = dev.request("PATCH", "/api/v1/spool/%d" % ids[0],
                                json.dumps({"remaining_weight": 0.0, "archived": True}).encode(),
                                {"Content-Type": "text/plain"})
        try:
            j18 = json.loads(b18.decode("utf-8"))
        except Exception:
            j18 = {}
        st_chk, sp_chk = dev.get_json("/api/v1/spool/%d" % ids[0])
        after18 = sp_chk.get("remaining_weight") if isinstance(sp_chk, dict) else None
        unchanged18 = (st_chk == 200 and after18 is not None and before18 is not None
                       and abs(float(after18) - float(before18)) <= 0.5)
        ls18_ok = (st18 == 422 and j18.get("code") == "LS-18" and unchanged18)
        # Free one active slot, then bring an archived spool back.
        dev.request("DELETE", "/api/v1/spool/%d" % ids[1])
        st_r, _ = dev.request("PATCH", "/api/v1/spool/100000",
                              json.dumps({"archived": False}).encode(),
                              {"Content-Type": "text/plain"})
        s_r = dev.status() or {}
        restore_ok = (st_r == 200 and s_r.get("active") == 400 and s_r.get("archive") == 1999)
    elif export_ok:
        import_ok = False

    lines += ["## Messwerte", "",
              "| Messung | Wert |", "|---|---|",
              "| 400 Spulen anlegen | %.1f s (%.1f ms/Spule) |" % (create_s, create_s * 1000 / 400),
              "| 1000 Wägungen | %.1f s (# %.1f ms, Median %.1f ms) |" % (
                  weigh_s, statistics.mean(weigh_ms), statistics.median(weigh_ms)),
              "| Antwortzeit Tag (scan) (a) ohne Stand | # %.1f ms |" % scan_avg_a,
              "| Antwortzeit Tag (scan) (b) waehrend Stand | # %.1f ms (Stand lief: %s, nach Scan: %s) |" % (
                  scan_avg_b, "ja" if writing_started else "nein",
                  "ja" if writing_still else "nein"),
              "| Interner RAM frei vorher/nachher | %d / %d B (belegt %d B) |" % (
                  base_heap, s_mid.get("heap_free", 0), heap_used),
              "| heap_min | %d B |" % heap_min,
              "| PSRAM belegt | %d B von %d B |" % (psram_total_used, psram_size),
              "| Neustart bis bereit | %.1f s |" % start_s,
              "| Dauer eines Stands | %.1f s |" % stand_s,
              "| Spulen nach Neustart abweichend | %d |" % mismatch,
              "| Export | %s |" % mark(export_ok),
              "| Import und Vergleich | %s |" % mark(import_ok), "",
              "## Budgets", "",
              "| Budget | Grenze | Ergebnis |", "|---|---|---|",
              "| Firmware | < 150 KB mehr | im CI/PR gemessen |",
              "| Interner RAM, Lager an | unter 1 KB mehr | %s |" % mark(heap_used < 1024, "%d B" % heap_used),
              "| PSRAM, Lager an (400 aktiv) | unter 350 KB | %s |" % mark(
                  0 <= psram_total_used < 350 * 1024, "%d B" % psram_total_used),
              "| Antwortzeit Spule per Tag (a) ohne Stand | unter 20 ms | %s |" % mark(
                  scan_avg_a < 20.0, "%.1f ms" % scan_avg_a),
              "| Antwortzeit Spule per Tag (b) waehrend Stand | unter 20 ms, Stand pausiert | %s |" % mark(
                  bool(writing_started) and bool(writing_still) and scan_avg_b < 20.0,
                  "%.1f ms" % scan_avg_b),
              "| 400 aktiv nach Neustart | 0 Abweichungen | %s |" % mark(mismatch == 0, "%d" % mismatch),
              "| Export -> leeren -> Import | gleich | %s |" % mark(import_ok),
              "| 2.000 archivierte Spulen importiert | archive == 2000 | %s |" % mark(archive_ok, str(archive_count)),
              "| Archiv voll (2001.) | 422 LS-18 | %s |" % mark(ls18_ok),
              "| Archiv zurueckholen | aktiv 400, Archiv 1999 | %s |" % mark(restore_ok),
              ""]
    report = "\n".join(lines)
    if args.out:
        open(args.out, "w", encoding="utf-8").write(report + "\n")
    else:
        print(report)
    return 0


# ---------------------------------------------------------------- C2

def shelly_set(plug, turn):
    mode, _, host = plug.partition("http://")
    url = (host if mode else plug).rstrip("/") + "/relay/0?turn=" + ("on" if turn else "off")
    if not url.startswith("http"):
        url = "http://" + url
    try:
        with urllib.request.urlopen(url, timeout=5) as r:
            r.read()
        return True
    except Exception:
        return False


def cmd_c2(args):
    dev = Device(args.base)
    lines = ["# C2 Stromausfall-Automat", "",
             "Basis: %s, Shelly: %s, Durchgänge: %d" % (args.base, args.shelly, args.turns),
             "Datum: %s" % time.strftime("%Y-%m-%d %H:%M:%S"), "",
             "| Durchgang | Wartung | Änderung | Ergebnis | Anmerkung |", "|---:|---|---|---|---|"]
    s = wait_ready(dev, 60)
    if not s:
        print("device not reachable", file=sys.stderr)
        return 2
    st, v = dev.get_json("/api/v1/vendor")
    st, f = dev.post_json("/api/v1/filament", {"name": "Power Test", "material": "PLA",
                                              "density": 1.24, "diameter": 1.75, "color_hex": "000000"})
    fid = f.get("id") if isinstance(f, dict) else None
    st, sp = dev.post_json("/api/v1/spool", {"filament_id": fid, "initial_weight": 1000,
                                             "remaining_weight": 1000, "spool_weight": 200})
    sid = sp.get("id") if isinstance(sp, dict) else None
    if not sid:
        print("could not create test spool", file=sys.stderr)
        return 2
    rnd = random.Random(42)
    ok_rounds = 0
    for n in range(1, args.turns + 1):
        shelly_set(args.shelly, True)
        if not wait_ready(dev, args.ready_timeout):
            lines.append("| %d | nein | - | rot | nicht bereit |" % n)
            continue
        value = rnd.randint(0, 1000)
        st, _ = dev.request("PATCH", "/api/v1/spool/%d" % sid,
                            json.dumps({"remaining_weight": value}).encode(),
                            {"Content-Type": "text/plain"})
        confirmed = (st == 200)
        note = ""
        if args.abort_writing and (n % 10 == 0):
            dev.post("/api/local/test/state")
            wait_until(lambda: (dev.status() or {}).get("writing"), 2.0, 0.02)
            note = "Abbruch beim Standschreiben"
        time.sleep(rnd.uniform(0.2, 3.0))
        shelly_set(args.shelly, False)
        time.sleep(5.0)
        shelly_set(args.shelly, True)
        s2 = wait_ready(dev, args.ready_timeout)
        if not s2:
            lines.append("| %d | nein | %s | rot | nicht bereit nach Neustart |" % (n, value))
            continue
        st, got = dev.get_json("/api/v1/spool/%d" % sid)
        gv = got.get("remaining_weight") if isinstance(got, dict) else None
        okay = (not confirmed) or (gv is not None and abs(float(gv) - value) <= 0.5)
        if not okay:
            note += " anderer Wert %s" % gv
        card_ok = not s2.get("card_failed")
        if not card_ok:
            note += " card_failed"
        res = "grün" if (okay and card_ok) else "rot"
        if res == "grün":
            ok_rounds += 1
        lines.append("| %d | ja | %s | %s | %s |" % (n, value, res, note.strip()))
    lines += ["", "Ergebnis: %d von %d Durchgängen grün." % (ok_rounds, args.turns), ""]
    report = "\n".join(lines)
    if args.out:
        open(args.out, "w", encoding="utf-8").write(report + "\n")
    else:
        print(report)
    return 0 if ok_rounds == args.turns else 1


# ---------------------------------------------------------------- C3

C3_EXPECT = {"LS-18": 422, "LS-20": 503}


def cmd_c3(args):
    dev = Device(args.base)
    lines = ["# C3 Fehler erzwingen", "",
             "Basis: %s" % args.base, "Datum: %s" % time.strftime("%Y-%m-%d %H:%M:%S"), "",
             "| Code | HTTP erwartet | HTTP bekommen | Code in Antwort | Protokolleintrag | Ergebnis |",
             "|---|---:|---:|---|---|---|"]
    all_ok = True
    for code, want in C3_EXPECT.items():
        st, body = dev.post("/api/local/test/fault", "code=" + code)
        try:
            j = json.loads(body.decode("utf-8"))
        except Exception:
            j = {}
        got_code = j.get("code") == code
        st_log, log = dev.request("GET", "/api/log?src=int")
        text = log.decode("utf-8", "replace") if st_log == 200 else ""
        logged = ("LS E %s forced" % code) in text
        okay = (st == want and got_code and logged)
        all_ok = all_ok and okay
        lines.append("| %s | %d | %d | %s | %s | %s |" % (
            code, want, st, "ja" if got_code else "nein", "ja" if logged else "nein",
            "grün" if okay else "rot"))
    st_c, _ = dev.post("/api/local/test/corrupt_catalog")
    st, body = dev.request("GET", "/api/v1/external/manufacturer")
    try:
        j = json.loads(body.decode("utf-8"))
    except Exception:
        j = {}
    cat_ok = (st_c == 200 and st == 422 and j.get("code") == "LS-11")
    lines.append("")
    lines.append("Katalog beschädigt (echter Header-Schaden): %s (HTTP %d, code %s)" % (
        "grün" if cat_ok else "rot", st, j.get("code")))
    all_ok = all_ok and cat_ok
    # Real LS-06: corrupt both stands, restart, boot must report LS_ERR_NO_STAND,
    # then set up a fresh inventory again so the device is usable afterwards.
    st6, _ = dev.post("/api/local/test/corrupt_stands")
    boot_ok = False
    if st6 == 200:
        dev.post("/api/restart")
        time.sleep(1.5)
        wait_until(dev.reachable, 60, 0.2)
        s6 = wait_until(lambda: (dev.status() or {}).get("boot") == 14, 10, 0.1)
        boot_ok = bool(s6)
        if boot_ok:
            dev.post("/api/local/test/new")
            time.sleep(1.5)
            wait_ready(dev, 60)
    lines.append("")
    lines.append("Staende ungueltig (echter Schaden + Neustart): %s (boot %s, HTTP %d)" % (
        "grün" if boot_ok else "rot", (dev.status() or {}).get("boot"), st6))
    all_ok = all_ok and boot_ok
    # Real LS-04: fail every card write, trigger a stand write three times.
    stf, _ = dev.post("/api/local/test/fault_write", "1")
    lw_ok = False
    if stf == 200:
        for _ in range(3):
            dev.post("/api/local/test/state")
            time.sleep(0.4)
        s4 = wait_until(lambda: (dev.status() or {}).get("card_failed") == 1, 20, 0.2)
        log_ok = False
        stlog, logb = dev.request("GET", "/api/log?src=int")
        if stlog == 200 and "LS E LS-04" in logb.decode("utf-8", "replace"):
            log_ok = True
        lw_ok = bool(s4) and log_ok
        dev.post("/api/local/test/fault_write", "0")
        dev.post("/api/local/test/state")
        wait_ready(dev, 60)
    lines.append("")
    lines.append("Karte schreibt nicht (echter Schreibfehler + Standversuch): %s" % (
        "grün" if lw_ok else "rot"))
    all_ok = all_ok and lw_ok
    # Real LS-05: journal full on a write.
    st_v, vend = dev.post_json("/api/v1/vendor", {"name": "C3 Vendor"})
    vid = vend.get("id") if isinstance(vend, dict) else None
    st_f, fil = dev.post_json("/api/v1/filament", {"name": "C3 Fil", "material": "PLA",
                                                   "vendor_id": vid, "density": 1.24,
                                                   "diameter": 1.75, "color_hex": "000000"})
    fid = fil.get("id") if isinstance(fil, dict) else None
    st_p, sp = dev.post_json("/api/v1/spool", {"filament_id": fid, "initial_weight": 1000,
                                               "remaining_weight": 1000, "spool_weight": 200})
    sid = sp.get("id") if isinstance(sp, dict) else None
    ls05_ok = False
    if sid:
        dev.post("/api/local/test/fault_write", "2")
        st5, b5 = dev.request("PATCH", "/api/v1/spool/%d" % sid,
                              json.dumps({"remaining_weight": 500}).encode(),
                              {"Content-Type": "text/plain"})
        try:
            j5 = json.loads(b5.decode("utf-8"))
        except Exception:
            j5 = {}
        stlog, logb = dev.request("GET", "/api/log?src=int")
        ls05_ok = (st5 == 503 and j5.get("code") == "LS-05" and stlog == 200 and
                   "LS E LS-05" in logb.decode("utf-8", "replace"))
        dev.post("/api/local/test/fault_write", "0")
        dev.request("DELETE", "/api/v1/spool/%d" % sid)
    lines.append("Puffer voll (echter Journal-Voll-Fehler): %s" % ("grün" if ls05_ok else "rot"))
    all_ok = all_ok and ls05_ok
    lines += ["", "Hinweis: LS-18/20 werden über die Testroute ausgelöst (Code, HTTP-Status, "
              "Logzeile); LS-04, LS-05, LS-06 und LS-11 werden echt ausgelöst.", ""]
    report = "\n".join(lines)
    if args.out:
        open(args.out, "w", encoding="utf-8").write(report + "\n")
    else:
        print(report)
    return 0 if all_ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c1 = sub.add_parser("c1")
    c1.add_argument("--base", default="http://spoolmanscale.local")
    c1.add_argument("--out")
    c2 = sub.add_parser("c2")
    c2.add_argument("--base", default="http://spoolmanscale.local")
    c2.add_argument("--shelly", required=True, help="host or URL of the Shelly plug")
    c2.add_argument("--turns", type=int, default=200)
    c2.add_argument("--ready-timeout", type=float, default=60.0)
    c2.add_argument("--abort-writing", action="store_true")
    c2.add_argument("--out")
    c3 = sub.add_parser("c3")
    c3.add_argument("--base", default="http://spoolmanscale.local")
    c3.add_argument("--out")
    args = ap.parse_args()
    if args.cmd == "c1":
        return cmd_c1(args)
    if args.cmd == "c2":
        return cmd_c2(args)
    if args.cmd == "c3":
        return cmd_c3(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
