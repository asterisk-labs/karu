"""Loopback HTTP fixture for the compiled Karu integration test."""

from __future__ import annotations

import email.utils
import http.server
import subprocess
import sys
import threading
import time
import urllib.parse


DATA = bytes((index * 31 + 7) & 0xFF for index in range(4096))
LARGE_DATA = bytes((index * 31 + 7) & 0xFF for index in range(128 * 1024))
DOWNLOAD_PROBE_DATA = bytes((index * 31 + 7) & 0xFF for index in range(3 * 1024 * 1024 + 123))
# Simulate GCS serving decompressed bytes instead of the stored object.
DECODED = bytes((index * 17 + 3) & 0xFF for index in range(8192))
# An older version of /resume/changed, replaced while a read was resuming.
REPLACED = bytes(0xFF - byte for byte in DATA)


class Server(http.server.ThreadingHTTPServer):
    # Accept a full batch of connections without SYN retries from a small backlog.
    request_queue_size = 128


class RedirectTargetHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    # Avoid delayed ACK stalls between the separate header and body writes.
    disable_nagle_algorithm = True
    leaked_header = threading.Event()

    def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        if self.headers.get("X-Karu-Secret") or self.headers.get("Authorization"):
            RedirectTargetHandler.leaked_header.set()
        range_header = self.headers.get("Range", "")
        if not range_header.startswith("bytes=") or "-" not in range_header:
            self.send_error(400)
            return
        first_text, last_text = range_header[6:].split("-", 1)
        first = int(first_text)
        last = min(int(last_text), len(DATA) - 1)
        body = DATA[first : last + 1]
        self.send_response(206)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Range", f"bytes {first}-{last}/{len(DATA)}")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, _format: str, *_args: object) -> None:
        pass


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True
    retries = 0
    large_error_retries = 0
    large_error_connection = None
    large_size_retries = 0
    large_size_connection = None
    size_connection = None
    region_retries = 0
    late_region_retries = 0
    same_region_requests = 0
    regional_lock = threading.Lock()
    regional_misrouted = 0
    retry_date_requests = 0
    download_retries = 0
    download_lock = threading.Lock()
    download_active = 0
    download_max_active = 0
    download_ranges: list[tuple[int, int, str | None]] = []
    download_probe_active = 0
    download_probe_max_active = 0
    download_probe_ranges: list[tuple[int, int, str | None]] = []
    cancel_started = threading.Event()
    cancel_range_ok = False
    redirect_target_port = 0
    odd_lock = threading.Lock()
    odd_seen: set[str] = set()
    gauge_active = 0
    gauge_max = 0
    resume_requests: dict[str, list[tuple[int, str | None]]] = {}
    ends_requests: dict[str, list[tuple[str, str]]] = {}

    def reply(self, status: int, body: bytes = b"", **headers: str) -> None:
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def first_time(self, scenario: str) -> bool:
        with Handler.odd_lock:
            seen = scenario in Handler.odd_seen
            Handler.odd_seen.add(scenario)
        return not seen

    def odd(self, scenario: str) -> None:
        """Answers for test_http_responses.cpp, most of them wrong on purpose."""
        range_header = self.headers.get("Range", "")
        if range_header.startswith("bytes=-"):
            first, last = max(0, len(DATA) - int(range_header[7:])), len(DATA) - 1
        else:
            first_text, last_text = range_header[6:].split("-", 1)
            first, last = int(first_text), min(int(last_text), len(DATA) - 1)
        body = DATA[first : last + 1]
        content_range = f"bytes {first}-{last}/{len(DATA)}"
        if scenario in ("two-ranges", "two-answers"):
            # The invalid one ends past its own total. The other is valid, but it
            # contradicts the one that answers the request.
            valid = [f"bytes 7-7/{len(DATA)}", content_range]
            self.send_response(206)
            self.send_header("Content-Length", "1")
            for value in valid if scenario == "two-answers" else [content_range, "bytes 0-0/0"]:
                self.send_header("Content-Range", value)
            self.end_headers()
            self.wfile.write(body[:1])
        elif scenario == "short-200":
            self.send_response(200)
            self.send_header("Content-Range", f"bytes 0-{len(DATA) - 1}/{len(DATA)}")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.wfile.write(b"32\r\n" + DATA[:50] + b"\r\n0\r\n\r\n")
        elif scenario == "partial-200":
            self.reply(200, DATA[100:200], Content_Range=f"bytes 100-199/{len(DATA)}")
        elif scenario == "two-labels":
            self.send_response(200)
            self.send_header("Content-Length", "100")
            for value in (f"bytes 100-199/{len(DATA)}", f"bytes 0-{len(DATA) - 1}/{len(DATA)}"):
                self.send_header("Content-Range", value)
            self.end_headers()
            self.wfile.write(DATA[100:200])
        elif scenario == "unreadable-200":
            self.reply(200, DATA[100:200], Content_Range=f"bytes=100-199/{len(DATA)}")
        elif scenario == "whole-200":
            self.reply(200, DATA, Content_Range=f"bytes 0-{len(DATA) - 1}/{len(DATA)}")
        elif scenario == "upper-units":
            self.reply(206, body, Content_Range=content_range.replace("bytes", "BYTES"))
        elif scenario == "moved":
            self.reply(302, Location="/odd/upper-units", Content_Range="bytes 7-7/9")
        elif scenario == "empty-200":
            self.reply(200, ETag='"v2"')
        elif scenario in ("weak-v1", "weak-v2"):
            tag = scenario.removeprefix("weak-")
            self.reply(206, body, Content_Range=content_range, ETag=f'W/"{tag}"')
        elif scenario == "echo-url":
            self.reply(
                403, b"denied: https://storage.example.test/key?X-Amz-Signature=do-not-log"
            )
        elif scenario.startswith("brief-"):
            time.sleep(0.6)
            self.reply(206, body, Content_Range=content_range)
        elif scenario.startswith("regrown"):
            # The object grows by one byte after the first request, or the server
            # stops stating its size.
            grown = not self.first_time(scenario)
            data = DATA + b"\0" if grown else DATA
            total = "*" if grown and scenario == "regrown-unknown" else len(data)
            if scenario == "regrown-whole" and grown:
                self.reply(200, data)
            else:
                self.reply(206, body, Content_Range=f"bytes {first}-{last}/{total}")
        elif scenario == "torn":
            # The weak ETag keeps the bytes of the interrupted answer from being
            # resumed, and they differ from the ones that replace them.
            torn = self.first_time(scenario)
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Range", content_range)
            self.send_header("ETag", 'W/"v1"')
            self.end_headers()
            if torn:
                # Two chunks, so the second one starts after the first part.
                body = REPLACED[first : last + 1]
                self.wfile.write(body[:30])
                self.wfile.flush()
                time.sleep(0.1)
                self.wfile.write(body[30:50])
            else:
                self.wfile.write(body)
            self.wfile.flush()
            self.close_connection = torn
        elif scenario == "much-later":
            self.reply(503, b"busy", Retry_After="60")
        elif scenario == "gauge":
            # Hold every answer until three requests are here, and a moment longer
            # for one too many.
            with Handler.odd_lock:
                Handler.gauge_active += 1
                Handler.gauge_max = max(Handler.gauge_max, Handler.gauge_active)
            give_up = time.monotonic() + 5
            while Handler.gauge_max < 3 and time.monotonic() < give_up:
                time.sleep(0.005)
            time.sleep(0.05)
            with Handler.odd_lock:
                Handler.gauge_active -= 1
            self.reply(206, body, Content_Range=content_range)
        elif scenario == "gauge-verdict":
            self.reply(206, bytes([Handler.gauge_max]), Content_Range="bytes 0-0/1")
        elif scenario == "owner":
            # Each bucket accepts only the key named after it.
            bucket = self.path.split("/")[1]
            if f" Credential={bucket}-key/" in self.headers.get("Authorization", ""):
                self.reply(206, body, Content_Range=content_range)
            else:
                self.reply(403, b"signed with the key of another bucket")
        elif scenario == "to-a-cdn":
            if self.headers.get("Authorization") != "Bearer hub-token":
                self.reply(401, b"missing bearer token")
                return
            self.reply(302, Location=f"http://127.0.0.1:{Handler.redirect_target_port}/object")
        else:
            self.reply(404, b"unknown scenario")

    def resume(self, scenario: str) -> None:
        """Interrupt the first response; resume_verdict checks the retry requests."""
        first_text, last_text = self.headers.get("Range", "bytes=0-0")[6:].split("-", 1)
        first = int(first_text)
        last = min(int(last_text), len(DATA) - 1)
        seen = Handler.resume_requests.setdefault(scenario, [])
        seen.append((first, self.headers.get("If-Match")))
        etag = 'W/"v1"' if scenario == "weak" else '"v1"'
        if scenario == "invalid":
            etag = "v1"
        if scenario == "ignored":
            cut = len(seen) == 1
            self.send_response(200)
            self.send_header("Content-Length", str(len(DATA)))
            self.send_header("ETag", etag)
            self.end_headers()
            try:
                self.wfile.write(DATA[: first + (last + 1 - first) // 2] if cut else DATA)
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            self.close_connection = cut
            return
        if len(seen) == 1:
            source = REPLACED if scenario in ("changed", "wildcard", "list") else DATA
            body = source[first : last + 1]
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(DATA)}")
            self.send_header("ETag", etag)
            self.end_headers()
            self.wfile.write(body[: len(body) // 2])
            self.wfile.flush()
            self.close_connection = True
            return
        if scenario == "changed" and len(seen) == 2:
            self.reply(412, b"replaced", ETag='"v2"')
            return
        if scenario == "untagged" and len(seen) == 2:
            body = REPLACED[first : last + 1]
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(DATA)}")
            self.end_headers()
            self.wfile.write(body[: len(body) // 2])
            self.wfile.flush()
            self.close_connection = True
            return
        body = DATA[first : last + 1]
        self.reply(
            206,
            body,
            Content_Range=f"bytes {first}-{last}/{len(DATA)}",
            ETag='"v2"' if scenario in ("changed", "wildcard", "list") else etag,
        )

    def resume_verdict(self, scenario: str) -> bool:
        seen = Handler.resume_requests.get(scenario, [])
        if len(seen) < 2:
            return False
        (first, first_pin), (second, second_pin) = seen[0], seen[1]
        requested = {
            "strong": 300,
            "scatter": 150,
            "caller": 300,
            "weak": 300,
            "changed": 300,
            "ignored": 300,
            "wildcard": 300,
            "list": 300,
            "invalid": 300,
            "untagged": 300,
        }
        cut = first + requested[scenario] // 2
        if scenario in ("strong", "scatter", "ignored"):
            return len(seen) == 2 and first_pin is None and (second, second_pin) == (cut, '"v1"')
        if scenario == "caller":
            return len(seen) == 2 and first_pin == '"v1"' and (second, second_pin) == (cut, '"v1"')
        if scenario in ("weak", "invalid"):
            return len(seen) == 2 and (second, second_pin) == (first, None)
        if scenario in ("wildcard", "list"):
            pin = "*" if scenario == "wildcard" else '"v1", "v2"'
            return len(seen) == 2 and first_pin == pin and (second, second_pin) == (first, pin)
        if scenario in ("changed", "untagged"):
            return (
                len(seen) == 3
                and (second, second_pin) == (cut, '"v1"')
                and seen[2] == (first, None)
            )
        return False

    def ends(self, path: str) -> None:
        """Serve karu_client_read_ends; ends_verdict checks the requests."""
        scenario = path.rsplit("/ends/", 1)[1]
        range_header = self.headers.get("Range", "")
        if_match = self.headers.get("If-Match")
        Handler.ends_requests.setdefault(path, []).append((range_header, if_match or ""))
        data = {"short": DATA[:50], "empty": b"", "refused-suffix-empty": b""}.get(scenario, DATA)
        suffix = range_header.startswith("bytes=-")
        etag = '"e2"' if scenario == "changed" and suffix else '"e1"'
        # Azure answers a suffix range with the whole blob.
        if scenario == "whole" or (
            suffix and (scenario == "no-suffix" or path.startswith("/container/"))
        ):
            self.reply(200, data, ETag=etag)
            return
        if suffix and scenario.startswith("refused-suffix"):
            self.reply(501, b"Unsupported client range")
            return
        if if_match not in (None, etag):
            self.reply(412, b"changed", ETag=etag)
            return
        if suffix:
            first = max(0, len(data) - int(range_header[7:]))
            last = len(data) - 1
        else:
            first_text, last_text = range_header[6:].split("-", 1)
            first, last = int(first_text), min(int(last_text), len(data) - 1)
        if first >= len(data):
            self.reply(416, Content_Range=f"bytes */{len(data)}", ETag=etag)
            return
        self.reply(
            206,
            data[first : last + 1],
            Content_Range=f"bytes {first}-{last}/{len(data)}",
            ETag=etag,
        )

    def ends_verdict(self, path: str) -> bool:
        head = ("bytes=0-99", "")
        suffix = ("bytes=-100", "")
        tail = ("bytes=3996-4095", '"e1"')
        expected = {
            "/ends/object": [head, suffix],
            "/ends/no-suffix": [head, suffix, tail],
            "/ends/whole": [head, suffix, tail],
            "/ends/refused-suffix": [head, suffix, ("bytes=0-0", ""), tail],
            "/ends/window": [("bytes=100-119", ""), ("bytes=130-149", "")],
            "/ends/inside": [("bytes=100-149", "")],
            "/container/ends/azure": [head, tail],
        }
        return sorted(Handler.ends_requests.get(path, [])) == sorted(expected[path])

    def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        path = urllib.parse.urlsplit(self.path).path
        if path.startswith("/ends-verdict/"):
            verdict = self.ends_verdict(path.removeprefix("/ends-verdict"))
            self.reply(206, b"\x01" if verdict else b"\x00", Content_Range="bytes 0-0/1")
            return
        if path == "/download-verdict":
            expected = {(0, 511, None)} | {
                (offset, offset + 511, '"download-v1"') for offset in range(512, 4096, 512)
            }
            with Handler.download_lock:
                valid = (
                    2 <= Handler.download_max_active <= 3
                    and len(Handler.download_ranges) == len(expected)
                    and set(Handler.download_ranges) == expected
                )
            self.reply(206, b"\x01" if valid else b"\x00", Content_Range="bytes 0-0/1")
            return
        if path == "/download-probe-verdict":
            expected = {
                (0, 1024 * 1024 - 1, None),
                (1024 * 1024, 3 * 1024 * 1024 - 1, '"probe-v1"'),
                (3 * 1024 * 1024, len(DOWNLOAD_PROBE_DATA) - 1, '"probe-v1"'),
            }
            with Handler.download_lock:
                valid = (
                    Handler.download_probe_max_active == 2
                    and len(Handler.download_probe_ranges) == len(expected)
                    and set(Handler.download_probe_ranges) == expected
                )
            self.reply(206, b"\x01" if valid else b"\x00", Content_Range="bytes 0-0/1")
            return
        if "/odd/" in path:
            self.odd(path.rsplit("/odd/", 1)[1])
            return
        if "/ends/" in path:
            self.ends(path)
            return
        if path.startswith("/resume/"):
            self.resume(path.removeprefix("/resume/"))
            return
        if path.startswith("/resume-verdict/"):
            verdict = self.resume_verdict(path.removeprefix("/resume-verdict/"))
            self.reply(206, b"\x01" if verdict else b"\x00", Content_Range="bytes 0-0/1")
            return
        if path == "/cancel-ready":
            if not Handler.cancel_started.is_set() or not Handler.cancel_range_ok:
                self.reply(425, b"not ready")
                return
            self.reply(206, DATA[:1], Content_Range=f"bytes 0-0/{len(DATA)}")
            return
        if path == "/redirect-leak-status":
            leaked = b"\x01" if RedirectTargetHandler.leaked_header.is_set() else b"\x00"
            self.reply(206, leaked, Content_Range="bytes 0-0/1")
            return
        if path.endswith("/missing"):
            self.reply(404, b"missing")
            return
        if path == "/unauthorized":
            self.reply(401, b"unauthorized")
            return
        if path == "/not-implemented":
            self.reply(501, b"not implemented")
            return
        if path == "/utf8-error":
            # 'x' puts the 200-byte summary limit inside a two-byte sequence.
            self.reply(404, b"x" + b"\xc3\xa9" * 150)
            return
        if path == "/user-agent" and not self.headers.get("User-Agent", "").startswith("karu/"):
            self.reply(400, b"missing karu user agent")
            return
        if path == "/retry" and Handler.retries == 0:
            Handler.retries += 1
            self.reply(503, b"try again", Retry_After="0")
            return
        if path == "/download-retry" and Handler.download_retries == 0:
            Handler.download_retries += 1
            self.reply(503, b"try again", Retry_After="0")
            return
        if path.startswith("/scatter-retry/") and self.first_time(path):
            self.reply(503, b"try again", Retry_After="0")
            return
        if path == "/retry-after-deadline":
            self.reply(503, b"try later", Retry_After="60")
            return
        if path == "/retry-date-deadline" and Handler.retry_date_requests == 0:
            Handler.retry_date_requests += 1
            retry_at = email.utils.formatdate(time.time() + 60, usegmt=True)
            self.reply(503, b"try later", Retry_After=retry_at)
            return
        if path == "/large-error-retry":
            if Handler.large_error_retries == 0:
                Handler.large_error_retries += 1
                Handler.large_error_connection = self.connection
                self.reply(503, b"x" * 8192, Retry_After="0")
                return
            if self.connection is not Handler.large_error_connection:
                self.reply(409, b"connection was not reused")
                return
        if path == "/large-size-retry":
            if Handler.large_size_retries == 0:
                Handler.large_size_retries += 1
                Handler.large_size_connection = self.connection
                self.reply(503, b"x" * 8192, Retry_After="0")
                return
            if self.connection is not Handler.large_size_connection:
                self.reply(409, b"connection was not reused")
                return
        if path == "/size-reuse":
            if Handler.size_connection is None:
                Handler.size_connection = self.connection
            elif self.connection is not Handler.size_connection:
                self.reply(409, b"connection was not reused")
                return
        if path == "/redirect":
            self.reply(302, Location="/object")
            return
        if path == "/redirect-cross-origin":
            self.reply(
                302,
                Location=f"http://127.0.0.1:{Handler.redirect_target_port}/object",
            )
            return
        if path == "/redirect-no-reason":
            # send_response always writes a reason phrase, which HTTP/1.1 makes optional.
            location = f"http://127.0.0.1:{Handler.redirect_target_port}/object"
            self.wfile.write(
                b"HTTP/1.1 302\r\n"
                + f"Location: {location}\r\n".encode("ascii")
                + b"Content-Length: 0\r\n\r\n"
            )
            return
        if path == "/redirect-same-origin-header":
            self.reply(
                302,
                Location=f"http://127.0.0.1:{self.server.server_port}/require-secret",
            )
            return
        if path == "/redirect-relative-colon":
            self.reply(
                302,
                Location="/require-secret:variant?next=https://example.test/a:b",
            )
            return
        if path == "/require-secret" and self.headers.get("X-Karu-Secret") != "sentinel":
            self.reply(400, b"missing redirect header")
            return
        if path == "/require-secret:variant" and self.headers.get("X-Karu-Secret") != "sentinel":
            self.reply(400, b"missing redirect header")
            return
        if path.endswith("/require-bearer") and self.headers.get("Authorization") != (
            "Bearer file-token"
        ):
            self.reply(401, b"missing bearer token")
            return
        if path == "/redirect-ftp":
            self.reply(302, Location="ftp://127.0.0.1:1/object")
            return
        if path == "/signed-redirect" or path == "/bucket/signed-redirect":
            self.reply(302, b"x" * 1024, Location="/object")
            return
        if path == "/bucket/region" and Handler.region_retries == 0:
            Handler.region_retries += 1
            self.reply(
                400,
                b"<Error><Code>AuthorizationHeaderMalformed</Code>"
                b"<Region>us-west-2</Region></Error>",
            )
            return
        if path == "/late/region" and Handler.late_region_retries == 0:
            Handler.late_region_retries += 1
            self.reply(
                400,
                b"<Error><Code>AuthorizationHeaderMalformed</Code><Message>"
                + b"x" * 1024
                + b"</Message><Region>us-west-2</Region></Error>",
            )
            return
        if path.startswith("/regional/"):
            # The bucket lives in us-west-2 and refuses requests signed for elsewhere.
            if "/us-west-2/s3/aws4_request" not in self.headers.get("Authorization", ""):
                with Handler.regional_lock:
                    Handler.regional_misrouted += 1
                self.reply(
                    400,
                    b"<Error><Code>AuthorizationHeaderMalformed</Code>"
                    b"<Region>us-west-2</Region></Error>",
                )
                return
        if path == "/regional-verdict":
            with Handler.regional_lock:
                learned_once = Handler.regional_misrouted == 1
            self.reply(206, b"\x01" if learned_once else b"\x00", Content_Range="bytes 0-0/1")
            return
        if path == "/bucket/bad-region":
            self.reply(403, b"forbidden", X_Amz_Bucket_Region="us west/2")
            return
        if path == "/same/region" and Handler.same_region_requests == 0:
            Handler.same_region_requests += 1
            self.reply(403, b"forbidden", X_Amz_Bucket_Region="us-east-1")
            return
        if path == "/bucket/credential-refresh":
            authorization = self.headers.get("Authorization", "")
            if authorization.startswith("Bearer "):
                current = authorization.removeprefix("Bearer ")
            else:
                current = self.headers.get("x-amz-security-token")
            if current != "fresh":
                if authorization.startswith("AWS4-HMAC-SHA256 "):
                    self.reply(400, b"<Error><Code>ExpiredToken</Code></Error>")
                else:
                    self.reply(401, b"expired")
                return
        if path == "/container/credential-refresh":
            if self.headers.get("Authorization") != "Bearer fresh":
                self.reply(401, b"expired")
                return
        if path == "/account/product/credential-refresh":
            if self.headers.get("x-amz-security-token") != "fresh":
                self.reply(401, b"expired")
                return
        if path == "/etag" and self.headers.get("If-Match") not in (None, '"e1"'):
            self.reply(412, b"changed")
            return
        if path.endswith("/precondition") and self.headers.get("If-Match") != '"v1"':
            self.reply(412, b"changed")
            return
        if path == "/ignore-range":
            self.reply(200, DATA)
            return
        if path == "/bucket/gzip-stored" and "gzip" not in self.headers.get(
            "Accept-Encoding", ""
        ):
            # GCS ignores Range when decompressing the stored object.
            self.reply(
                200,
                DECODED,
                X_Goog_Stored_Content_Encoding="gzip",
                Warning="214 UploadServer gunzipped",
            )
            return
        if path == "/no-content":
            self.reply(204)
            return
        if path == "/non-authoritative":
            self.reply(203, DATA)
            return
        if path == "/unknown-size":
            self.reply(206, DATA[:1], Content_Range="bytes 0-0/*")
            return
        if path == "/oversized-size-body":
            self.reply(206, DATA[:2], Content_Range=f"bytes 0-0/{len(DATA)}")
            return
        if path == "/missing-size-body":
            self.reply(206, Content_Range=f"bytes 0-0/{len(DATA)}")
            return
        if path == "/invalid-empty-size":
            self.reply(416, Content_Range="garbage/0")
            return
        if path == "/empty":
            self.reply(416, Content_Range="bytes */0")
            return

        range_header = self.headers.get("Range", "")
        if not range_header.startswith("bytes=") or "-" not in range_header:
            self.reply(400, b"missing range")
            return
        if path == "/subfile-coalesced" and range_header != "bytes=176-343":
            self.reply(409, b"subfile requests were not coalesced")
            return
        if path == "/submit-separate" and range_header not in ("bytes=0-23", "bytes=24-47"):
            self.reply(409, b"submit override did not disable coalescing")
            return
        if path == "/scatter-chunks" and range_header != "bytes=1000-79999":
            self.reply(409, b"scatter requests were not coalesced")
            return
        if path == "/cancel-coalesced":
            Handler.cancel_range_ok = range_header == "bytes=576-799"
            Handler.cancel_started.set()
            if not Handler.cancel_range_ok:
                self.reply(409, b"cancel requests were not coalesced")
                return
            time.sleep(4)
        if path == "/slow":
            time.sleep(4)
        first_text, last_text = range_header[6:].split("-", 1)
        first = int(first_text)
        if (
            path == "/download-changed"
            and self.headers.get("If-Match") == '"download-v1"'
            and first > 0
        ):
            self.reply(412, b"changed", ETag='"download-v2"')
            return
        if path == "/scatter-chunks":
            source = LARGE_DATA
        elif path == "/download-probe":
            source = DOWNLOAD_PROBE_DATA
        else:
            source = DATA
        last = min(int(last_text), len(source) - 1)
        if path == "/download-retry":
            with Handler.download_lock:
                Handler.download_active += 1
                Handler.download_max_active = max(
                    Handler.download_max_active, Handler.download_active
                )
                Handler.download_ranges.append((first, last, self.headers.get("If-Match")))
            time.sleep(0.05)
            with Handler.download_lock:
                Handler.download_active -= 1
        if path == "/download-probe":
            with Handler.download_lock:
                Handler.download_probe_active += 1
                Handler.download_probe_max_active = max(
                    Handler.download_probe_max_active, Handler.download_probe_active
                )
                Handler.download_probe_ranges.append((first, last, self.headers.get("If-Match")))
            if self.headers.get("If-Match") is not None:
                time.sleep(0.05)
            with Handler.download_lock:
                Handler.download_probe_active -= 1
        if first >= len(source):
            self.reply(416, Content_Range=f"bytes */{len(source)}")
            return
        body = source[first : last + 1]
        if path == "/truncated":
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(DATA)}")
            self.end_headers()
            self.wfile.write(body[: max(1, len(body) // 2)])
            self.wfile.flush()
            self.close_connection = True
            return
        if path in ("/chunked", "/short-chunked", "/long-chunked"):
            # Without Content-Length, only Content-Range tells how long the body should be.
            if path == "/short-chunked":
                body = body[: len(body) // 2]
            elif path == "/long-chunked":
                body += b"\x00" * 4
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(DATA)}")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            at = 0
            for chunk_size in (1, 17, 3, 64, 5, 257):
                if at == len(body):
                    break
                chunk = body[at : at + chunk_size]
                self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii"))
                self.wfile.write(chunk + b"\r\n")
                at += len(chunk)
            if at < len(body):
                chunk = body[at:]
                self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii"))
                self.wfile.write(chunk + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
            return
        reported_first = 0 if path == "/bad-range" else first
        reported_last = reported_first + len(body) - 1
        if path == "/bad-range-end":
            reported_last += 1
        if path == "/scatter-chunks":
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header(
                "Content-Range", f"bytes {reported_first}-{reported_last}/{len(source)}"
            )
            self.end_headers()
            at = 0
            chunk_sizes = (1, 16383, 7, 32768)
            chunk = 0
            while at < len(body):
                end = min(len(body), at + chunk_sizes[chunk % len(chunk_sizes)])
                self.wfile.write(body[at:end])
                self.wfile.flush()
                at = end
                chunk += 1
            return
        extra = {}
        if path == "/bucket/gzip-stored":
            extra = {
                "Content_Encoding": "gzip",
                "X_Goog_Stored_Content_Encoding": "gzip",
            }
        if path == "/transformed":
            extra = {"Warning": '214 proxy "Transformation Applied"'}
        if path == "/etag":
            extra = {"ETag": '"e1"'}
        if path in ("/download", "/download-retry", "/download-changed"):
            extra = {"ETag": '"download-v1"'}
        if path == "/download-probe":
            extra = {"ETag": '"probe-v1"'}
        if path == "/ignores-if-match":
            # Ignore If-Match but report the served version, as some CDNs do.
            extra = {"ETag": '"e2"'}
        if path == "/weak-etag":
            extra = {"ETag": 'W/"e1"'}
        if path == "/invalid-etag":
            extra = {"ETag": "e1"}
        self.reply(
            206,
            body,
            Content_Range=f"bytes {reported_first}-{reported_last}/{len(source)}",
            **extra,
        )

    def log_message(self, _format: str, *_args: object) -> None:
        pass


def main() -> int:
    if len(sys.argv) != 2:
        return 2
    target = Server(("127.0.0.1", 0), RedirectTargetHandler)
    Handler.redirect_target_port = target.server_address[1]
    server = Server(("127.0.0.1", 0), Handler)
    target_worker = threading.Thread(target=target.serve_forever, daemon=True)
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    target_worker.start()
    worker.start()
    try:
        completed = subprocess.run(
            [sys.argv[1], str(server.server_address[1])], check=False
        )
        return completed.returncode
    finally:
        server.shutdown()
        target.shutdown()
        worker.join()
        target_worker.join()
        server.server_close()
        target.server_close()


if __name__ == "__main__":
    raise SystemExit(main())
