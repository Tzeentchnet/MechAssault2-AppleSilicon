"""The installer's readers of what the relay answers (kit/installer/selfupdate.py check: /v1/latest; report.py send, check_replies,
send_answer, mark_seen) and of the reply store file (report.store_read). The fuzz bytes are the answer body, served by a fake
connection (first byte even: HTTP 200, odd: an HTTP error status carrying the body); nothing touches the network or the
player's folders. Each of these promises never to raise; the harness also checks that what they return is safe to show and use."""
import email.message
import io
import os
import re
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
os.environ['MA2_UPDATE_RELAY'] = 'https://relay.invalid'
os.environ['MA2_REPORT_RELAY'] = 'https://relay.invalid'
os.environ.pop('MA2_SELF_UPDATE', None)
import report  # noqa: E402
import selfupdate  # noqa: E402

TMP = Path(tempfile.gettempdir()) / ('fuzz_inst_update_%d' % os.getpid())
TMP.mkdir(parents=True, exist_ok=True)
ZIP = TMP / 'r.zip'
ZIP.write_bytes(b'PK\x03\x04' + b'\0' * 64)
STORE = TMP / 'reports.txt'
_BODY = [b'', 200]


class _Resp(io.BytesIO):
    status = 200

    def __enter__(self): return self

    def __exit__(self, *a): self.close()


class _Opener:
    def open(self, req, timeout=None):
        body, status = _BODY
        if status != 200:
            raise urllib.error.HTTPError(req.full_url, status, 'error', email.message.Message(), io.BytesIO(body))
        return _Resp(body)


urllib.request.build_opener = lambda *a, **k: _Opener()
selfupdate._opener = lambda: _Opener()

SEEDS = [b'{"ok": true, "latest": "9.9.9", "sha256": "' + b'a' * 64 + b'", "size": 20000000, "asset": "MechAssault 2 Expanded Installer.exe"}',
         b'{"ok": true, "id": "MA2-ABCDEF", "message": "Thanks"}',
         b'{"ok": true, "replies": [{"id": "MA2-ABCDEF", "n": 1, "text": "Hello\\nthere", "at": "2026-12-01", "can_answer": true}]}',
         b'{"ok": false, "message": "Too many reports"}']
DICT = ['"ok"', '"latest"', '"sha256"', '"size"', '"asset"', '"id"', '"message"', '"replies"', '"n"', '"text"', '"at"',
        '"can_answer"', 'true', 'false', 'null', '"MA2-ABCDEF"', '1e999', '[]', '{}']
SHOWABLE = re.compile(r'[\x00-\x08\x0b-\x1f\x7f-\x9f  ‪-‮⁦-⁩]')


def check(data):
    status = 200 if not data or not data[0] & 1 else (404, 409, 413, 429, 500)[data[0] % 5]
    _BODY[:] = [data[1:] if data else b'', status]
    STORE.write_text(report.STORE_HEADER + 'MA2-ABCDEF %s %s %s\n' % (report.today().isoformat(), report.today().isoformat(), 'ab' * 32),
                     encoding='utf-8')
    r = selfupdate.check('1.0.0')
    if r['ok'] and not (selfupdate.SHA_RE.match(r['sha256']) and selfupdate.MIN_BYTES <= r['size'] <= selfupdate.MAX_BYTES):
        raise AssertionError('update check accepted %r' % r)
    r = report.send(str(ZIP), 'text', url='https://relay.invalid')
    if not isinstance(r['message'], str) or (r['ok'] and not report.REPORT_ID.match(r['id'])):
        raise AssertionError('send returned %r' % r)
    for reply in report.check_replies(url='https://relay.invalid', path=str(STORE)):
        if not isinstance(reply['n'], int) or SHOWABLE.search(reply['text']) or reply['id'] != 'MA2-ABCDEF':
            raise AssertionError('reply %r' % reply)
    r = report.send_answer('MA2-ABCDEF', 'words', url='https://relay.invalid', path=str(STORE))
    if not isinstance(r['message'], str):
        raise AssertionError('answer returned %r' % r)
    report.mark_seen('MA2-ABCDEF', 1, url='https://relay.invalid', path=str(STORE))
    STORE.write_bytes(data)                       # the store file itself, damaged
    report.store_read(str(STORE))
    report.check_replies(url='https://relay.invalid', path=str(STORE))
