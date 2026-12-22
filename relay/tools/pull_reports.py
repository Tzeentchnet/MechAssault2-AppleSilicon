"""Download new MechAssault 2 reports with the read-only pull key. Python 3.8+, standard library only.

    py -3.13 -I pull_reports.py                    the last 14 days into %USERPROFILE%\\MA2-Reports
    py -3.13 -I pull_reports.py --days 30 --dest D:\\reports
    py -3.13 -I pull_reports.py --json             the new reports as JSON (nothing else on stdout)

The pull key (set once on the relay with set_pull_key.py) comes from the environment variable MA2_PULL_KEY, else from
the key file %LOCALAPPDATA%\\MA2Relay\\pull.key (or --keyfile). It may only list and download reports: it cannot
delete, reply, announce or change anything, and it is not the owner key. The key is sent in the X-MA2-Pull-Key header
only, never in a URL, and never printed.

Every report of the last N days whose zip is not in the destination folder yet is downloaded to <id>.zip.part, checked
with zipfile (never extracted), then renamed to <id>.zip. An existing file is never overwritten. One line is printed per
new report: id, kind, version, received date (UTC). Exit code 0 when nothing failed, 1 when a download failed, 2 when
the list could not be fetched (no key, key refused, relay unreachable). For a minute after set_pull_key.py some
Cloudflare servers may not have the new key yet: a 401 is asked again after 3 and 10 seconds before it counts.
"""

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile

ID_RE = re.compile(r"^MA2-[A-Z2-7]{6}$")
DEFAULT_RELAY = "https://ma2-report-relay.ma2-relay.workers.dev"
ENV_KEY = "MA2_PULL_KEY"
HEADER = "X-MA2-Pull-Key"
USER_AGENT = "ma2-pull-reports"
RETRY_401 = (3, 10)                # seconds to wait before asking again after a 401 (new key still spreading)
REFUSED = ("The relay refused the pull key. It is not set on this relay yet, or it was changed: "
           "run set_pull_key.py again (it writes a new key file).")


def default_keyfile():
    base = os.environ.get("LOCALAPPDATA") or os.path.join(os.path.expanduser("~"), "AppData", "Local")
    return os.path.join(base, "MA2Relay", "pull.key")


def default_dest():
    return os.path.join(os.environ.get("USERPROFILE") or os.path.expanduser("~"), "MA2-Reports")


def clean_key(s):
    # whitespace, line breaks and control characters around or inside a pasted key are dropped
    return "".join(ch for ch in str(s or "") if ch.isprintable() and not ch.isspace())


def read_key(env=None, keyfile=None):
    """(key, source): the environment first, then the key file. key is "" when neither has one."""
    env = os.environ if env is None else env
    k = clean_key(env.get(ENV_KEY, ""))
    if k:
        return k, "environment"
    path = keyfile or default_keyfile()
    try:
        with open(path, "r", encoding="utf-8-sig") as f:
            k = clean_key(f.read(4096))
    except OSError:
        k = ""
    return k, ("key file" if k else "")


class PullError(Exception):
    pass


class Relay:
    def __init__(self, url, key, timeout=120, retry_401=None):
        u = urllib.parse.urlparse(url)
        local = u.hostname in ("localhost", "127.0.0.1", "::1")
        if u.scheme != "https" and not (u.scheme == "http" and local):
            raise PullError("relay URL must be https:// (http:// only for localhost testing)")
        if u.query or u.fragment:
            raise PullError("relay URL must not have a query or fragment")
        self.base = url.rstrip("/")
        self.key = key
        self.timeout = timeout
        self.retry_401 = tuple(RETRY_401 if retry_401 is None else retry_401)

    def open(self, path):
        # Right after set_pull_key.py, some Cloudflare instances still run without the new secret for a minute and
        # answer 401: ask again a little later before calling the key refused.
        for wait in self.retry_401 + (None,):
            req = urllib.request.Request(self.base + path, method="GET")
            req.add_header(HEADER, self.key)
            req.add_header("User-Agent", USER_AGENT)
            try:
                return urllib.request.urlopen(req, timeout=self.timeout)
            except urllib.error.HTTPError as e:
                if e.code != 401 or wait is None:
                    return self._fail(path, e)
                e.close()
                time.sleep(wait)
            except urllib.error.URLError as e:
                raise PullError(f"cannot reach the relay: {e.reason}")
            except OSError as e:
                raise PullError(f"cannot reach the relay: {e}")

    @staticmethod
    def _fail(path, e):
        body = e.read()[:300].decode("utf-8", "replace")
        e.close()
        if e.code in (401, 403) or (e.code == 404 and path.startswith("/v1/admin/")):
            raise PullError(REFUSED)
        try:
            body = json.loads(body).get("message") or body
        except (ValueError, AttributeError):
            pass
        raise PullError(f"relay error {e.code}: {body}")

    def list(self, days):
        with self.open(f"/v1/admin/reports?days={int(days)}") as r:
            data = json.loads(r.read())
        if not isinstance(data, dict) or not isinstance(data.get("reports"), list):
            raise PullError("the relay's list was not understood")
        return data["reports"]

    def download(self, rid, path):
        with self.open(f"/v1/report/{rid}") as r, open(path, "wb") as f:
            while True:
                chunk = r.read(1 << 20)
                if not chunk:
                    break
                f.write(chunk)


def received_text(s):
    # "2026-11-30T14:02:11.123Z" -> "2026-11-30 14:02Z"; anything else as given (cut short)
    m = re.match(r"^(\d{4}-\d\d-\d\d)T(\d\d:\d\d)", str(s or ""))
    return f"{m.group(1)} {m.group(2)}Z" if m else str(s or "?")[:20]


def safe(s, n=24):
    s = re.sub(r"[^0-9A-Za-z.+_\-]", "", str(s or ""))[:n]
    return s or "?"


def check_zip(path):
    """None when the file is a readable zip whose members all pass their CRC check, else the reason."""
    try:
        with zipfile.ZipFile(path) as z:
            bad = z.testzip()
        return None if bad is None else f"damaged member {bad!r}"
    except Exception as e:          # BadZipFile, zlib.error, OSError, ...: any failure means damaged
        return f"not a valid zip ({e.__class__.__name__})"


def pull(relay, dest, days, log=print, err=None):
    """Download every listed report not in dest yet. Returns (new, failed): new = list of dicts, failed = list of ids."""
    err = err or (lambda s: print(s, file=sys.stderr))
    os.makedirs(dest, exist_ok=True)
    reports = relay.list(days)
    new, failed = [], []
    for rep in sorted(reports, key=lambda x: str(x.get("received") or "")):
        rid = str(rep.get("id") or "")
        if not ID_RE.match(rid):
            continue                    # never trust a name from the network as a file name
        final = os.path.join(dest, rid + ".zip")
        if os.path.exists(final):
            continue
        part = final + ".part"
        try:
            relay.download(rid, part)
            why = check_zip(part)
            if why:
                raise PullError(why)
            os.rename(part, final)      # fails rather than replace a file that appeared meanwhile
        except (PullError, OSError) as e:
            failed.append(rid)
            try:
                os.remove(part)
            except OSError:
                pass
            err(f"{rid}: not downloaded: {e}")
            continue
        item = {"id": rid, "kind": safe(rep.get("kind")), "version": safe(rep.get("version"), 32),
                "received": str(rep.get("received") or ""), "file": final}
        new.append(item)
        log(f"{rid}  {item['kind']:<12} {item['version']:<12} {received_text(item['received'])}")
    return new, failed


def main(argv=None):
    ap = argparse.ArgumentParser(description="Download new MechAssault 2 reports with the read-only pull key.")
    ap.add_argument("--days", type=int, default=14, help="how many days back to list (1-92, default 14)")
    ap.add_argument("--dest", default=None, help=r"destination folder (default %%USERPROFILE%%\MA2-Reports)")
    ap.add_argument("--json", action="store_true", help="print the new reports as JSON instead of one line each")
    ap.add_argument("--relay", default=DEFAULT_RELAY, help="relay address (default: the production relay)")
    ap.add_argument("--keyfile", default=None, help=r"key file (default %%LOCALAPPDATA%%\MA2Relay\pull.key)")
    a = ap.parse_args(argv)
    if not 1 <= a.days <= 92:
        print("--days must be between 1 and 92", file=sys.stderr)
        return 2
    key, _ = read_key(keyfile=a.keyfile)
    if not key:
        print(f"No pull key: set {ENV_KEY}, or run set_pull_key.py once (it writes {a.keyfile or default_keyfile()}).",
              file=sys.stderr)
        return 2
    dest = os.path.abspath(a.dest or default_dest())
    try:
        relay = Relay(a.relay, key)
        new, failed = pull(relay, dest, a.days, log=(lambda s: None) if a.json else print)
    except PullError as e:
        print(str(e), file=sys.stderr)
        return 2
    if a.json:
        print(json.dumps(new, indent=1))
    elif not new and not failed:
        print(f"No new reports in the last {a.days} days ({dest}).")
    if failed:
        print(f"{len(failed)} report(s) not downloaded: {', '.join(failed)}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.exit(main())
