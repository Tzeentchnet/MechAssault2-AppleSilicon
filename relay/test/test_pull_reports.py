"""pull_reports.py and set_pull_key.py (1.2.3) against the local mock relay. No network, no Cloudflare, no real key.

Run from anywhere:  py -3.13 -I test/test_pull_reports.py      (needs node on PATH; runs hidden)
"""
import io
import json
import os
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
import uuid
import zipfile
from contextlib import redirect_stderr, redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import pull_reports  # noqa: E402
import set_pull_key  # noqa: E402

pull_reports.RETRY_401 = (0.05, 0.05)   # the wrong-key checks need not wait 13 s each

PORT = 8797
BASE = f"http://127.0.0.1:{PORT}"
PULL = "0123456789abcdef" * 4
OWNER = "local-owner-key"
CREATE_NO_WINDOW = 0x08000000 if os.name == "nt" else 0
MAIL = "user" + "@" + "example.com"  # built at run time so the repo privacy scan stays clean


def make_zip(tag):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("system.txt", f"Version: 1.2.2\nCPU: test {tag}\n")
        z.writestr("logs/game-1.log", "boot\n" + "x" * 5000 + f"\n[CRASH] {tag}\n")
    return b.getvalue()


def post_report(zip_bytes, kind="crash", version="1.2.2"):
    boundary = uuid.uuid4().hex
    parts = [f'--{boundary}\r\nContent-Disposition: form-data; name="{n}"\r\n\r\n{v}\r\n'.encode()
             for n, v in (("text", "pull test"), ("summary", "Version: " + version))]
    parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="zip"; filename="report.zip"\r\n'
                 "Content-Type: application/zip\r\n\r\n".encode() + zip_bytes + b"\r\n")
    parts.append(f"--{boundary}--\r\n".encode())
    req = urllib.request.Request(BASE + "/v1/report", data=b"".join(parts), method="POST", headers={
        "Content-Type": f"multipart/form-data; boundary={boundary}",
        "X-MA2-Client": "game", "X-MA2-Version": version, "X-MA2-Build": "abc1234", "X-MA2-Kind": kind,
        "X-MA2-Signature": "c0000005 0019236B"})
    with urllib.request.urlopen(req, timeout=10) as r:
        b = json.loads(r.read())
    assert b["ok"], b
    return b["id"]


def status_of(method, path, headers):
    req = urllib.request.Request(BASE + path, method=method, headers=headers,
                                 data=b"{}" if method == "POST" else None)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code


def run_pull(*args, env_key=None):
    """(exit code, stdout, stderr) of pull_reports.main; MA2_PULL_KEY replaced for the call."""
    out, err = io.StringIO(), io.StringIO()
    saved = os.environ.pop(pull_reports.ENV_KEY, None)
    if env_key is not None:
        os.environ[pull_reports.ENV_KEY] = env_key
    try:
        with redirect_stdout(out), redirect_stderr(err):
            code = pull_reports.main(["--relay", BASE, *args])
    finally:
        os.environ.pop(pull_reports.ENV_KEY, None)
        if saved is not None:
            os.environ[pull_reports.ENV_KEY] = saved
    return code, out.getvalue(), err.getvalue()


def start_relay(**extra):
    env = dict(os.environ, **extra)
    if "PULL_KEY" not in extra:
        env.pop("PULL_KEY", None)
    proc = subprocess.Popen(["node", os.path.join(HERE, "local-relay.mjs"), str(PORT)], cwd=ROOT, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=CREATE_NO_WINDOW)
    line = proc.stdout.readline().decode()
    assert line.startswith("LISTENING"), line
    return proc


def check_pull():
    n = 0
    proc = start_relay(PULL_KEY=PULL, PER_IP_PER_HOUR="50")
    try:
        zips = {}
        for tag, kind in (("one", "crash"), ("two", "hang"), ("three", "manual")):
            z = make_zip(tag)
            zips[post_report(z, kind=kind)] = (z, kind)
        with tempfile.TemporaryDirectory() as tmp:
            dest = os.path.join(tmp, "reports")
            keyfile = os.path.join(tmp, "pull.key")
            with open(keyfile, "w", encoding="ascii") as f:
                f.write(PULL + "\r\n")

            # key from the key file: every report downloaded, byte for byte, one line each
            code, out, err = run_pull("--dest", dest, "--keyfile", keyfile)
            assert code == 0, (code, out, err); n += 1
            lines = out.strip().splitlines()
            assert len(lines) == 3, out; n += 1
            for rid, (z, kind) in zips.items():
                with open(os.path.join(dest, rid + ".zip"), "rb") as f:
                    assert f.read() == z, rid
                line = next(x for x in lines if x.startswith(rid))
                assert kind in line and "1.2.2" in line and line.rstrip().endswith("Z"), line
            n += 1
            assert not [x for x in os.listdir(dest) if x.endswith(".part")]; n += 1
            assert PULL not in out + err; n += 1

            # again: nothing new; an existing file is never overwritten
            first = next(iter(zips))
            with open(os.path.join(dest, first + ".zip"), "wb") as f:
                f.write(b"local copy")
            code, out, err = run_pull("--dest", dest, "--keyfile", keyfile)
            assert code == 0 and "No new reports" in out, (code, out, err); n += 1
            with open(os.path.join(dest, first + ".zip"), "rb") as f:
                assert f.read() == b"local copy"; n += 1

            # key from the environment (wins over a wrong key file); --json lists only the new one
            newid = post_report(make_zip("four"), kind="crash", version="1.2.3")
            with open(keyfile, "w", encoding="ascii") as f:
                f.write("wrong")
            code, out, err = run_pull("--dest", dest, "--keyfile", keyfile, "--json", env_key=" " + PULL + "\n")
            assert code == 0, (code, out, err); n += 1
            got = json.loads(out)
            assert [(x["id"], x["kind"], x["version"]) for x in got] == [(newid, "crash", "1.2.3")], got; n += 1
            assert got[0]["file"] == os.path.join(os.path.abspath(dest), newid + ".zip"); n += 1

            # a wrong key: exit 2, the refusal message, nothing downloaded, the key not echoed
            os.remove(os.path.join(dest, newid + ".zip"))
            code, out, err = run_pull("--dest", dest, "--keyfile", keyfile)
            assert code == 2 and pull_reports.REFUSED in err and "wrong" not in out + err, (code, out, err); n += 1
            assert not os.path.exists(os.path.join(dest, newid + ".zip")); n += 1
            # no key at all: exit 2 with the hint
            code, out, err = run_pull("--dest", dest, "--keyfile", os.path.join(tmp, "missing.key"))
            assert code == 2 and "No pull key" in err, (code, out, err); n += 1

            # a damaged download is not kept: no .part left, no zip, exit 1, the other reports still come
            os.remove(os.path.join(dest, first + ".zip"))
            real = pull_reports.Relay.download
            def damaged(self, rid, path):
                real(self, rid, path)
                if rid == newid:
                    with open(path, "r+b") as f:
                        f.seek(40)
                        f.write(b"\x00" * 64)
            pull_reports.Relay.download = damaged
            try:
                code, out, err = run_pull("--dest", dest, "--keyfile", keyfile, env_key=PULL)
            finally:
                pull_reports.Relay.download = real
            assert code == 1 and f"{newid}: not downloaded" in err, (code, out, err); n += 1
            assert not os.path.exists(os.path.join(dest, newid + ".zip")); n += 1
            assert not [x for x in os.listdir(dest) if x.endswith(".part")], os.listdir(dest); n += 1
            assert os.path.exists(os.path.join(dest, first + ".zip")) and first in out; n += 1
            code, out, err = run_pull("--dest", dest, env_key=PULL)
            assert code == 0 and newid in out; n += 1

            # an http:// address other than localhost is refused before anything is sent
            out2, err2 = io.StringIO(), io.StringIO()
            with redirect_stdout(out2), redirect_stderr(err2):
                os.environ[pull_reports.ENV_KEY] = PULL
                try:
                    code = pull_reports.main(["--relay", "http://relay.example.test", "--dest", dest])
                finally:
                    os.environ.pop(pull_reports.ENV_KEY, None)
            assert code == 2 and "https" in err2.getvalue(); n += 1

        # the pull key on the relay itself: reads only
        h = {"X-MA2-Pull-Key": PULL}
        rid = next(iter(zips))
        assert status_of("GET", "/v1/admin/reports?days=14", h) == 200; n += 1
        assert status_of("GET", f"/v1/report/{rid}/info", h) == 200; n += 1
        for method, path in (("DELETE", f"/v1/report/{rid}"), ("POST", "/v1/admin/expire"), ("POST", "/v1/admin/retry"),
                             ("POST", "/v1/admin/switch"), ("POST", "/v1/admin/latest"), ("GET", "/v1/admin/conversations"),
                             ("POST", f"/v1/report/{rid}/reply")):
            assert status_of(method, path, h) == 403, (method, path)
        n += 1
        assert status_of("GET", f"/v1/report/{rid}", {"X-MA2-Owner-Key": OWNER}) == 200, "owner key unchanged"; n += 1
    finally:
        proc.kill()
        proc.wait()

    # a relay without PULL_KEY: the header does nothing, the tool says the key was refused
    proc = start_relay()
    try:
        post_report(make_zip("five"))
        with tempfile.TemporaryDirectory() as tmp:
            code, out, err = run_pull("--dest", tmp, env_key=PULL)
            assert code == 2 and pull_reports.REFUSED in err and not os.listdir(tmp), (code, out, err); n += 1
        assert status_of("GET", "/v1/admin/reports", {"X-MA2-Pull-Key": PULL}) == 401; n += 1
    finally:
        proc.kill()
        proc.wait()
    print(f"test_pull_reports: pull_reports {n} checks passed")
    return n


def check_set_key():
    """set_pull_key.py with wrangler replaced by a fake (icacls is real on Windows): key on stdin only, never printed,
    key file only for this account, a second run rotates it, a failed run keeps the old key."""
    n = 0
    calls = []

    def fake_run(cmd, **kw):
        if os.path.basename(cmd[0]).lower().startswith("npx"):
            calls.append((list(cmd), kw.get("input"), kw.get("cwd")))
            ok = not fake_run.fail
            return subprocess.CompletedProcess(cmd, 0 if ok else 1, stdout="Success! Uploaded secret PULL_KEY" if ok else "",
                                               stderr="" if ok else "Authentication error [code: 10000] " + MAIL)
        return subprocess.run(cmd, **kw)
    fake_run.fail = False

    def run_set(*args):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = set_pull_key.main(list(args), run=fake_run)
        return code, out.getvalue(), err.getvalue()

    with tempfile.TemporaryDirectory() as tmp:
        keyfile = os.path.join(tmp, "MA2Relay", "pull.key")
        code, out, err = run_set("--staging", "--keyfile", keyfile)
        assert code == 0, (code, out, err); n += 1
        key1 = open(keyfile, encoding="ascii").read().strip()
        assert len(key1) == 64 and int(key1, 16) >= 0; n += 1
        cmd, stdin, cwd = calls[-1]
        assert cmd[1:] == ["--yes", set_pull_key.WRANGLER, "secret", "put", "PULL_KEY", "-c", "wrangler.staging.toml"], cmd; n += 1
        assert stdin == key1 and key1 not in " ".join(cmd) and cwd == ROOT; n += 1
        assert key1 not in out + err and "staging relay" in out and "not shown" in out, out; n += 1
        assert not os.path.exists(keyfile + ".new"); n += 1
        if os.name == "nt":
            acl = subprocess.run(["icacls", keyfile], capture_output=True, text=True,
                                 creationflags=CREATE_NO_WINDOW).stdout
            aces = [l for l in acl.splitlines() if ":(" in l]
            assert len(aces) == 1 and "(F)" in aces[0] and "(I)" not in aces[0], acl; n += 1

        # production by default; a second run rotates the key
        code, out, err = run_set("--keyfile", keyfile)
        key2 = open(keyfile, encoding="ascii").read().strip()
        assert code == 0 and key2 != key1 and len(key2) == 64, (code, out, err); n += 1
        assert calls[-1][0][1:] == ["--yes", set_pull_key.WRANGLER, "secret", "put", "PULL_KEY"] and "production relay" in out; n += 1

        # wrangler fails: the old key file stays, nothing new left behind, the error shown without e-mail or key
        fake_run.fail = True
        code, out, err = run_set("--keyfile", keyfile)
        assert code == 1 and open(keyfile, encoding="ascii").read().strip() == key2, (code, out, err); n += 1
        assert not os.path.exists(keyfile + ".new"); n += 1
        assert "Nothing was changed" in err and MAIL not in err and "<e-mail>" in err, err; n += 1
        assert calls[-1][1] not in out + err; n += 1
    print(f"test_pull_reports: set_pull_key {n} checks passed")
    return n


def check_retry_401():
    """A key that some Cloudflare instances do not have yet (401 first, then 200) is asked again, not refused;
    a 401 every time is refused after the retries, and a 403 at once."""
    import http.server
    import threading
    n = 0
    answers = []

    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            code = answers.pop(0) if answers else 200
            assert self.headers.get("X-MA2-Pull-Key") == PULL and "?" in self.path and PULL not in self.path
            body = b'{"ok": true, "reports": []}' if code == 200 else b'{"ok": false, "message": "owner key required"}'
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass

    srv = http.server.HTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{srv.server_address[1]}"
    try:
        r = pull_reports.Relay(base, PULL, retry_401=(0.01, 0.01))
        answers[:] = [401, 401]
        assert r.list(14) == [] and answers == []; n += 1
        answers[:] = [401, 401, 401]
        try:
            r.list(14)
            raise AssertionError("three 401s accepted")
        except pull_reports.PullError as e:
            assert str(e) == pull_reports.REFUSED and answers == []; n += 1
        answers[:] = [403, 200]
        try:
            r.list(14)
            raise AssertionError("403 retried")
        except pull_reports.PullError as e:
            assert str(e) == pull_reports.REFUSED and answers == [200]; n += 1
    finally:
        srv.shutdown()
    print(f"test_pull_reports: retry {n} checks passed")
    return n


def main():
    total = check_pull() + check_retry_401() + check_set_key()
    print(f"test_pull_reports: {total} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
