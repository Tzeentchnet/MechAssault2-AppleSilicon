"""Make (or replace) the relay's read-only pull key. Run once by the owner; run again to rotate. Standard library only.

    py -3.13 -I set_pull_key.py               production relay (wrangler.toml)
    py -3.13 -I set_pull_key.py --staging     staging relay (wrangler.staging.toml)

What it does:
  1. makes a random 32-byte key (64 hex characters);
  2. writes it to %LOCALAPPDATA%\\MA2Relay\\pull.key (or --keyfile) first as pull.key.new, readable only by the current
     Windows account (icacls: inheritance removed, full control for this account only);
  3. sets it as the Worker secret PULL_KEY with `npx wrangler secret put PULL_KEY`, run from the relay folder, the key
     passed on stdin (never on a command line);
  4. only when that worked, replaces the key file with the new one, so a failed run leaves the old key working.
The key is never printed. pull_reports.py reads the key file. The pull key may only list and download reports; the
owner key is not touched. Wrangler must be logged in already (npx wrangler whoami).
"""

import argparse
import os
import re
import secrets
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
RELAY_DIR = os.path.dirname(HERE)
WRANGLER = "wrangler@4.168.0"      # the version the relay is deployed with
SECRET = "PULL_KEY"
EMAIL_RE = re.compile(r"[\w.+-]+@[\w-]+(\.[\w-]+)+")


def default_keyfile():
    base = os.environ.get("LOCALAPPDATA") or os.path.join(os.path.expanduser("~"), "AppData", "Local")
    return os.path.join(base, "MA2Relay", "pull.key")


def current_sid():
    """The current account's SID ("S-1-5-21-..."), or None."""
    try:
        out = subprocess.run(["whoami", "/user", "/fo", "csv", "/nh"], capture_output=True, text=True, timeout=30,
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    m = re.search(r'"(S-1-[0-9-]+)"', out or "")
    return m.group(1) if m else None


def restrict(path, run=subprocess.run):
    """Only the current Windows account may read the file. Returns True when icacls succeeded (always True elsewhere)."""
    if os.name != "nt":
        os.chmod(path, 0o600)
        return True
    sid = current_sid()
    who = f"*{sid}" if sid else f"{os.environ.get('USERDOMAIN', '')}\\{os.environ.get('USERNAME', '')}".lstrip("\\")
    r = run(["icacls", path, "/inheritance:r", "/grant:r", f"{who}:F"], capture_output=True, text=True, timeout=60,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    return r.returncode == 0


def put_secret(key, staging, run=subprocess.run):
    """npx wrangler secret put PULL_KEY, the key on stdin. Returns (ok, output with e-mail addresses removed)."""
    npx = shutil.which("npx") or "npx"
    cmd = [npx, "--yes", WRANGLER, "secret", "put", SECRET]
    if staging:
        cmd += ["-c", "wrangler.staging.toml"]
    env = dict(os.environ, WRANGLER_SEND_METRICS="false")
    try:
        r = run(cmd, cwd=RELAY_DIR, input=key, capture_output=True, text=True, encoding="utf-8", errors="replace",
                timeout=600, env=env)
    except (OSError, subprocess.SubprocessError) as e:
        return False, f"could not run npx: {e}"
    out = ((r.stdout or "") + (r.stderr or "")).replace(key, "<key>")
    return r.returncode == 0, EMAIL_RE.sub("<e-mail>", out)


def main(argv=None, run=subprocess.run, make_key=lambda: secrets.token_hex(32)):
    ap = argparse.ArgumentParser(description="Make or rotate the relay's read-only pull key (PULL_KEY).")
    ap.add_argument("--staging", action="store_true", help="the staging relay (wrangler.staging.toml)")
    ap.add_argument("--keyfile", default=None, help=r"where to keep the key (default %%LOCALAPPDATA%%\MA2Relay\pull.key)")
    a = ap.parse_args(argv)
    target = "staging relay (ma2-report-relay-staging)" if a.staging else "production relay (ma2-report-relay)"
    keyfile = os.path.abspath(a.keyfile or default_keyfile())
    new = keyfile + ".new"
    key = make_key()
    assert re.fullmatch(r"[0-9a-f]{64}", key)

    os.makedirs(os.path.dirname(keyfile), exist_ok=True)
    try:
        os.remove(new)
    except FileNotFoundError:
        pass
    # empty file first, ACL second, the key last: the key is never in a file others may read
    with open(new, "x", encoding="ascii"):
        pass
    if not restrict(new, run=run):
        os.remove(new)
        print(f"Could not limit {new} to your account (icacls failed). Nothing was changed.", file=sys.stderr)
        return 1
    with open(new, "w", encoding="ascii", newline="\n") as f:
        f.write(key + "\n")

    ok, out = put_secret(key, a.staging, run=run)
    if not ok:
        os.remove(new)
        tail = "\n".join(out.strip().splitlines()[-15:])
        print(f"wrangler could not set {SECRET} on the {target}. Nothing was changed (the old key, if any, still works).",
              file=sys.stderr)
        if tail:
            print(tail, file=sys.stderr)
        return 1
    os.replace(new, keyfile)
    restrict(keyfile, run=run)
    print(f"Done: made a new random pull key and set it as the secret {SECRET} on the {target}.")
    print(f"Saved it to {keyfile} (readable only by your Windows account). The key was not shown.")
    print("This key can only list and download reports. Any key made before this run no longer works.")
    print("Cloudflare may take a minute to have it everywhere; pull_reports.py waits and asks again meanwhile.")
    print("Run this again at any time to change the key.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
