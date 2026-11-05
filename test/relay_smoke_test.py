#!/usr/bin/env python3
"""
リレーサーバー動作テスト（Python版・Go版 共通 / 標準ライブラリのみ）

起動中のリレーに実際にHTTPリクエストを送り、仕様どおりに動くかを確認します。
どちらの実装も同じエンドポイント・同じ挙動なので、URLを変えるだけで両方を試せます。

  python3 relay_smoke_test.py --url http://localhost:8081 --key RELAY_KEY

テストのグループ:
  relay  リレー自身の機能（/health, 認証, /status, CORS）。GPU PCには触れません
  proxy  GPU PCのAPIへの中継（モデル一覧, チャット, SSE, 切断時の後始末）。
         GPU PCが寝ていれば、リレーが自動で起こします
  mock   --mock-port を付けたときだけ実行。モックのGPU APIを起動し、
         ヘッダー・圧縮・タイムアウト等を実機なしで確認します（下記）
  power  --power を付けたときだけ実行。実際にスリープ→自動起床を行います（数分かかります）

■ 実機で試す場合
  python3 relay_smoke_test.py --url http://relay.lan:8081 --key RELAY_KEY [--model NAME]
  --model を省略すると /v1/models の先頭のモデルを使います。
  既定ではGPU PCをスリープさせません（スリープさせるテストは --power のときだけ）。

■ モック（GPU PCなし）で試す場合
  1) リレーの設定を、モックを向くようにする（GPU PCの代わりにこのスクリプトが応答します）
       gpu_pc:
         host: 127.0.0.1
         api_port: 18080          # --mock-port と同じ値
         ssh_port: 18080          # Go版は「このポートへTCP接続できれば起動中」と判定する
         api_key: gpukey          # 任意（付けるとリレーが上流へ付け替える）
         ssh_user: x
         ssh_key: /tmp/dummy
         mac_address: "00:11:22:33:44:55"
       relay:
         host: 127.0.0.1
         api_key: relay-secret
         request_timeout: 3       # --idle-timeout 3 を付けると、固まった上流の打ち切りも確認できる
  2) Python版は起動確認に `ssh` を使うため、常に成功する偽の ssh を PATH の先頭に置く
       python3 relay_smoke_test.py --make-ssh-shim /tmp/fakebin
       PATH=/tmp/fakebin:$PATH python3 gpu_pc_relay_server.py --config config.yaml
     Go版はそのまま起動できます:  ./gpu-relay -config config.yaml
  3) python3 relay_smoke_test.py --url http://127.0.0.1:8081 --key relay-secret \\
         --mock-port 18080 --idle-timeout 3 --expect-upstream-auth "Bearer gpukey"

終了コード: 0 = FAILなし / 1 = FAILあり / 2 = 接続できない等
"""

import argparse
import gzip
import hashlib
import http.client
import http.server
import json
import os
import random
import socket
import stat
import sys
import threading
import time
from urllib.parse import urlsplit

USE_COLOR = sys.stdout.isatty()


def paint(text, code):
    return f"\033[{code}m{text}\033[0m" if USE_COLOR else text


class Fail(Exception):
    pass


class Skip(Exception):
    pass


class Warn(Exception):
    pass


def check(cond, msg="assertion failed"):
    if not cond:
        raise Fail(msg)


# ============================================================
# HTTPクライアント
# ============================================================

class Resp:
    def __init__(self, status, headers, body):
        self.status = status
        self.headers = headers  # [(name, value), ...] 同名ヘッダーも別々に保持
        self.body = body

    def header(self, name):
        for k, v in self.headers:
            if k.lower() == name.lower():
                return v
        return None

    def header_all(self, name):
        return [v for k, v in self.headers if k.lower() == name.lower()]

    def json(self):
        return json.loads(self.body.decode("utf-8"))


class Client:
    def __init__(self, args):
        u = urlsplit(args.url)
        self.https = u.scheme == "https"
        self.host = u.hostname
        self.port = u.port or (443 if self.https else 80)
        self.args = args
        self.key = args.key
        self.model = args.model
        self.mock = args.mock_port is not None
        self.auth_enabled = None

    def _conn(self, timeout=None):
        cls = http.client.HTTPSConnection if self.https else http.client.HTTPConnection
        return cls(self.host, self.port, timeout=timeout or self.args.timeout)

    def _headers(self, headers, auth):
        h = dict(headers or {})
        if auth and self.key and not any(k.lower() == "authorization" for k in h):
            h["Authorization"] = f"Bearer {self.key}"
        return h

    def request(self, method, path, headers=None, body=None, auth=True, timeout=None):
        conn = self._conn(timeout)
        try:
            conn.request(method, path, body=body, headers=self._headers(headers, auth))
            r = conn.getresponse()
            return Resp(r.status, r.getheaders(), r.read())
        finally:
            conn.close()

    def open_stream(self, method, path, headers=None, body=None, auth=True, timeout=None):
        """レスポンスヘッダーまで読んで (conn, resp) を返す。本文は呼び出し側が読む。"""
        conn = self._conn(timeout)
        conn.request(method, path, body=body, headers=self._headers(headers, auth))
        return conn, conn.getresponse()

    def status(self):
        r = self.request("GET", "/status")
        check(r.status == 200, f"/status が {r.status}")
        return r.json()

    def wait_in_flight_zero(self, limit):
        """処理中リクエスト数が 0 に戻るまでの秒数を返す（戻らなければ None）"""
        t0 = time.time()
        while time.time() - t0 < limit:
            if self.status().get("in_flight_requests") == 0:
                return time.time() - t0
            time.sleep(0.25)
        return None

    def need_auth(self):
        if not self.auth_enabled:
            raise Skip("リレーの認証が無効のためスキップ")

    def need_model(self):
        if not self.model:
            raise Skip("モデル名が不明（--model を指定してください）")


def read_sse(resp, t0, limit=None):
    """SSEの data 行を (経過秒, 内容) のリストで返す"""
    events = []
    while True:
        line = resp.readline()
        if not line:
            break
        line = line.strip()
        if line.startswith(b"data:"):
            events.append((time.time() - t0, line[5:].strip().decode("utf-8", "replace")))
            if limit and len(events) >= limit:
                break
    return events


def chat_body(model, stream, max_tokens, prompt="Count from 1 to 30, one number per line."):
    return json.dumps({
        "model": model,
        "messages": [{"role": "user", "content": prompt}],
        "max_tokens": max_tokens,
        "stream": stream,
    }).encode()


JSON_HDR = {"Content-Type": "application/json"}
TESTS = []


def test(group):
    def deco(fn):
        TESTS.append((group, fn.__name__, fn))
        return fn
    return deco


# ============================================================
# relay: リレー自身の機能（GPU PCには触れない）
# ============================================================

@test("relay")
def health_no_auth(c):
    r = c.request("GET", "/health", auth=False)
    check(r.status == 200, f"status={r.status}（認証なしで200を期待）")
    j = r.json()
    check(j.get("status") == "ok", f"body={j}")
    check(isinstance(j.get("gpu_pc_awake"), bool), f"gpu_pc_awake が bool でない: {j}")


@test("relay")
def auth_status_rejected(c):
    c.need_auth()
    r = c.request("GET", "/status", auth=False)
    check(r.status == 401, f"キーなし: status={r.status}（401を期待）")
    check("bearer" in (r.header("WWW-Authenticate") or "").lower(), "WWW-Authenticate: Bearer がない")
    r = c.request("GET", "/status", headers={"Authorization": "Bearer wrong-key"}, auth=False)
    check(r.status == 401, f"誤ったキー: status={r.status}")
    r = c.request("GET", "/status", headers={"Authorization": "Basic dXNlcjpwYXNz"}, auth=False)
    check(r.status == 401, f"Basic認証: status={r.status}")


@test("relay")
def auth_other_paths_rejected(c):
    c.need_auth()
    for method, path in (("POST", "/wake"), ("POST", "/sleep"), ("GET", c.args.models_path)):
        r = c.request(method, path, auth=False)
        check(r.status == 401, f"{method} {path} をキーなしで: status={r.status}（401を期待）")


@test("relay")
def status_fields(c):
    j = c.status()
    for k in ("gpu_pc_awake", "sleeping", "waking", "in_flight_requests", "idle_seconds", "keepalive_seconds"):
        check(k in j, f"/status に {k} がない: {j}")
    check(isinstance(j["in_flight_requests"], int), f"in_flight_requests が整数でない: {j}")


@test("relay")
def cors_preflight_without_auth(c):
    origin = "http://example.test"
    r = c.request("OPTIONS", "/v1/chat/completions", auth=False, headers={
        "Origin": origin,
        "Access-Control-Request-Method": "POST",
        "Access-Control-Request-Headers": "authorization,content-type",
    })
    check(r.status == 200, f"プリフライト: status={r.status}（認証なしで200を期待）")
    check(r.header("Access-Control-Allow-Origin") == origin,
          f"Allow-Origin={r.header('Access-Control-Allow-Origin')!r}")


@test("relay")
def cors_header_on_response(c):
    r = c.request("GET", "/health", auth=False, headers={"Origin": "http://example.test"})
    check(r.header("Access-Control-Allow-Origin"), "通常のレスポンスに Access-Control-Allow-Origin がない")


# ============================================================
# proxy: GPU PC（またはモック）への中継
# ============================================================

@test("proxy")
def models_list(c):
    t0 = time.time()
    r = c.request("GET", c.args.models_path, timeout=c.args.wake_timeout)
    check(r.status == 200, f"status={r.status} body={r.body[:200]!r}")
    j = r.json()
    items = (j.get("data") or j.get("models") or []) if isinstance(j, dict) else []
    ids = [m.get("id") or m.get("name") for m in items if isinstance(m, dict)]
    if not c.model and ids:
        c.model = ids[0]
    if time.time() - t0 > 5:
        print(f"       （初回の応答に {time.time() - t0:.1f}s かかりました: 自動起床した可能性があります）")


@test("proxy")
def chat_non_stream(c):
    c.need_model()
    r = c.request("POST", c.args.chat_path, headers=JSON_HDR, body=chat_body(c.model, False, 16))
    check(r.status == 200, f"status={r.status} body={r.body[:200]!r}")
    check("choices" in r.json(), f"choices がない: {r.body[:200]!r}")


@test("proxy")
def chat_stream(c):
    c.need_model()
    t0 = time.time()
    conn, resp = c.open_stream("POST", c.args.chat_path, headers=JSON_HDR,
                               body=chat_body(c.model, True, 40))
    try:
        check(resp.status == 200, f"status={resp.status}")
        ctype = resp.getheader("Content-Type") or ""
        check("text/event-stream" in ctype, f"Content-Type={ctype!r}")

        events = read_sse(resp, t0, limit=1)
        check(events, "最初のイベントが届かない")

        # ストリーミング中は「処理中」として数えられていること
        in_flight = c.status()["in_flight_requests"]
        slept = None
        if c.args.power and in_flight >= 1:
            # 処理中のスリープ要求は拒否されること（in_flight>=1 を確認できたときだけ送る）
            slept = c.request("POST", "/sleep").status

        events += read_sse(resp, t0)
    finally:
        conn.close()

    total = time.time() - t0
    strict = c.mock  # モックは生成速度が決まっているので厳密に判定する
    data = [e for e in events if e[1] != "[DONE]"]
    check(len(data) >= 1, "データイベントがない")

    if slept is not None:
        check(slept == 409, f"ストリーミング中の /sleep が {slept}（409を期待）")

    problems = []
    if in_flight < 1:
        problems.append(f"ストリーミング中の in_flight_requests={in_flight}（1以上を期待）")
    if len(data) >= 3 and events[-1][0] - events[0][0] < 0.3:
        problems.append("イベントが一度にまとめて届いた（バッファリングの疑い）")
    if events[-1][1] != "[DONE]":
        if strict:
            problems.append("最後が [DONE] でない")
        else:
            raise Warn("最後が [DONE] でない（サーバー依存の可能性）")
    if problems:
        if strict or total >= 1.0:
            raise Fail("; ".join(problems))
        raise Warn("判定不能（生成が速すぎる）: " + "; ".join(problems))


@test("proxy")
def in_flight_released_after_requests(c):
    waited = c.wait_in_flight_zero(5)
    check(waited is not None, "リクエスト完了後も in_flight_requests が 0 に戻らない（スリープが永久に抑止される）")


@test("proxy")
def disconnect_releases_in_flight(c):
    c.need_model()
    t0 = time.time()
    conn, resp = c.open_stream("POST", c.args.chat_path, headers=JSON_HDR,
                               body=chat_body(c.model, True, 400), timeout=c.args.timeout)
    try:
        check(resp.status == 200, f"status={resp.status}")
        check(read_sse(resp, t0, limit=1), "最初のイベントが届かない")
        check(c.status()["in_flight_requests"] >= 1, "ストリーミング中なのに in_flight_requests が 0")
        # クライアントが途中で突然切断する
        try:
            conn.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
    finally:
        conn.close()
    waited = c.wait_in_flight_zero(15)
    check(waited is not None, "切断から15秒たっても in_flight_requests が 0 に戻らない（上流接続のリーク）")
    print(f"       切断から {waited:.1f}s で解放")


@test("proxy")
def concurrent_requests(c):
    results = [None] * 8

    def worker(i):
        try:
            results[i] = c.request("GET", c.args.models_path, timeout=c.args.wake_timeout).status
        except Exception as e:  # noqa: BLE001
            results[i] = repr(e)

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(len(results))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(all(s == 200 for s in results), f"8並列の結果: {results}")


# ============================================================
# mock: モックGPU APIを使った詳細確認（--mock-port 指定時のみ）
# ============================================================

def echo(c, path="/_echo", method="GET", **kw):
    r = c.request(method, path, **kw)
    check(r.status == 200, f"{path}: status={r.status}")
    return r.json()


@test("mock")
def mock_sse_incremental(c):
    t0 = time.time()
    conn, resp = c.open_stream("GET", "/_sse")
    try:
        check(resp.status == 200, f"status={resp.status}")
        events = read_sse(resp, t0)
    finally:
        conn.close()
    check(len(events) == 3, f"イベント数={len(events)}（3を期待）")
    check(events[0][0] < 0.25, f"最初のチャンクが遅い（バッファリング？）: {events[0][0]:.2f}s")
    check(events[2][0] - events[0][0] >= 0.5, f"チャンクが時間差で届いていない: {[round(e[0], 2) for e in events]}")


@test("mock")
def mock_duplicate_set_cookie(c):
    r = c.request("GET", "/_cookies")
    check(r.status == 200, f"status={r.status}")
    cookies = r.header_all("Set-Cookie")
    check(len(cookies) == 2, f"Set-Cookie が {len(cookies)} 個: {cookies}（2個を期待。結合されると壊れる）")


@test("mock")
def mock_response_connection_listed_header(c):
    r = c.request("GET", "/_cookies")
    if r.header("X-Hop") is not None:
        raise Warn("Connection に列挙された X-Hop がクライアントに届いた"
                   "（上流が Connection: close を併記した場合、Go版は標準ライブラリの制約で除外できない。"
                   "既知。Python版では除外されるはず）")


@test("mock")
def mock_request_hop_by_hop_headers(c):
    j = echo(c, headers={"Connection": "X-Hop-Test", "X-Hop-Test": "1"})
    check(j["headers"].get("x-hop-test") is None, f"Connection 列挙ヘッダーが上流へ転送された: {j['headers']}")


@test("mock")
def mock_authorization_handling(c):
    j = echo(c)
    seen = j["headers"].get("authorization")
    expect = c.args.expect_upstream_auth
    if expect is not None:
        want = None if expect.lower() == "none" else expect
        check(seen == want, f"上流が受け取った Authorization={seen!r}（{want!r}を期待）")
    elif c.key:
        check(seen != f"Bearer {c.key}", "リレー用のキーが上流へ漏れている")
    else:
        raise Skip("--key か --expect-upstream-auth が必要")


@test("mock")
def mock_query_string_preserved(c):
    q = "a=1&a=2&b=%20x"
    j = echo(c, path="/_echo?" + q)
    check(j["query"] == q, f"query={j['query']!r}（{q!r}を期待）")


@test("mock")
def mock_request_body_integrity(c):
    payload = random.Random(1).randbytes(256 * 1024) if hasattr(random.Random, "randbytes") \
        else os.urandom(256 * 1024)
    j = echo(c, method="POST", headers={"Content-Type": "application/octet-stream"}, body=payload)
    check(j["body_len"] == len(payload), f"body_len={j['body_len']}（{len(payload)}を期待）")
    check(j["body_sha256"] == hashlib.sha256(payload).hexdigest(), "本文が壊れている")


@test("mock")
def mock_upstream_status_passthrough(c):
    for code in (404, 500, 503):
        r = c.request("GET", f"/_status/{code}")
        check(r.status == code, f"上流の {code} が {r.status} になった")
        check(r.json().get("code") == code, f"本文が保持されていない: {r.body[:100]!r}")


@test("mock")
def mock_compression_passthrough(c):
    payload = b"hello gzip " * 1000
    r = c.request("GET", "/_gzip", headers={"Accept-Encoding": "gzip"})
    check(r.status == 200, f"status={r.status}")
    check(r.header("Content-Encoding") == "gzip", f"Content-Encoding={r.header('Content-Encoding')!r}（gzipを期待）")
    check(gzip.decompress(r.body) == payload, "gzip本文が壊れている")
    r = c.request("GET", "/_gzip", headers={"Accept-Encoding": "identity"})
    check(r.header("Content-Encoding") is None,
          f"圧縮を要求していないのに Content-Encoding={r.header('Content-Encoding')!r}")
    check(r.body == payload, "非圧縮の本文が一致しない")


@test("mock")
def mock_stalled_upstream_is_cut_off(c):
    idle = c.args.idle_timeout
    if not idle:
        raise Skip("--idle-timeout を指定したときのみ（リレーの request_timeout と同じ値にする）")
    t0 = time.time()
    conn, resp = c.open_stream("GET", "/_stall", timeout=idle + 30)
    try:
        check(resp.status == 200, f"status={resp.status}")
        check(resp.read(5) == b"first", "最初のチャンクが届かない")
        try:
            resp.read()
        except (http.client.HTTPException, OSError):
            pass  # 途中で切断されるのが正しい挙動
    finally:
        conn.close()
    elapsed = time.time() - t0
    check(elapsed >= idle * 0.7, f"早すぎる打ち切り: {elapsed:.1f}s（無通信 {idle}s 未満）")
    check(elapsed <= idle + 8, f"固まった上流が {elapsed:.1f}s たっても切断されない（request_timeout={idle}）")
    waited = c.wait_in_flight_zero(5)
    check(waited is not None, "打ち切り後も in_flight_requests が 0 に戻らない")


# ============================================================
# power: 実際にスリープ→自動起床（--power 指定時のみ）
# ============================================================

@test("power")
def power_sleep_idempotent_and_wake(c):
    t0 = time.time()
    r = c.request("POST", "/sleep", timeout=c.args.sleep_timeout)
    check(r.status == 200, f"/sleep: status={r.status} body={r.body[:200]!r}")
    print(f"       スリープ完了まで {time.time() - t0:.1f}s")
    check(c.status()["gpu_pc_awake"] is False, "スリープ後も gpu_pc_awake が true")

    r = c.request("POST", "/sleep", timeout=c.args.sleep_timeout)
    check(r.status == 200, f"寝ている状態での /sleep: status={r.status}（200を期待）")

    t0 = time.time()
    r = c.request("POST", "/wake", timeout=c.args.wake_timeout)
    check(r.status == 200, f"/wake: status={r.status} body={r.body[:200]!r}")
    print(f"       起床まで {time.time() - t0:.1f}s")
    check(c.status()["gpu_pc_awake"] is True, "/wake 後も gpu_pc_awake が false")


@test("power")
def power_request_wakes_automatically(c):
    r = c.request("POST", "/sleep", timeout=c.args.sleep_timeout)
    check(r.status == 200, f"/sleep: status={r.status}")
    t0 = time.time()
    r = c.request("GET", c.args.models_path, timeout=c.args.wake_timeout)
    check(r.status == 200, f"スリープ中のリクエスト: status={r.status}（自動起床して200を期待）")
    print(f"       自動起床して応答するまで {time.time() - t0:.1f}s")


@test("power")
def power_parallel_requests_during_wake(c):
    r = c.request("POST", "/sleep", timeout=c.args.sleep_timeout)
    check(r.status == 200, f"/sleep: status={r.status}")
    results = [None] * 5

    def worker(i):
        try:
            results[i] = c.request("GET", c.args.models_path, timeout=c.args.wake_timeout).status
        except Exception as e:  # noqa: BLE001
            results[i] = repr(e)

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(len(results))]
    t0 = time.time()
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(all(s == 200 for s in results), f"起床中の5並列リクエスト: {results}")
    print(f"       全員が応答するまで {time.time() - t0:.1f}s")


# ============================================================
# モックGPU API
# ============================================================

GZIP_PAYLOAD = b"hello gzip " * 1000


class MockHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _send(self, code, body=b"", headers=(), ctype="application/json"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _start_stream(self, ctype="text/event-stream"):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

    def _chunk(self, data):
        self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data))
        self.wfile.flush()

    def _end_stream(self):
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()

    def do_GET(self):
        self._route()

    def do_POST(self):
        self._route()

    def _route(self):
        try:
            self._handle()
        except OSError:
            pass  # クライアント（リレー）が切断した

    def _handle(self):
        path, _, query = self.path.partition("?")
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))

        if path == "/v1/models":
            self._send(200, json.dumps({"object": "list", "data": [{"id": "mock-model", "object": "model"}]}).encode())
        elif path == "/v1/chat/completions":
            try:
                req = json.loads(body or b"{}")
            except ValueError:
                req = {}
            tokens = min(int(req.get("max_tokens") or 16), 600)
            if req.get("stream"):
                self._start_stream()
                for i in range(tokens):
                    ev = {"id": "mock", "choices": [{"index": 0, "delta": {"content": f"tok{i} "}}]}
                    self._chunk(b"data: " + json.dumps(ev).encode() + b"\n\n")
                    time.sleep(0.1)
                self._chunk(b"data: [DONE]\n\n")
                self._end_stream()
            else:
                self._send(200, json.dumps({"id": "mock", "choices": [
                    {"index": 0, "message": {"role": "assistant", "content": "mock reply"}}]}).encode())
        elif path == "/_sse":
            self._start_stream()
            for _ in range(3):
                self._chunk(b"data: chunk\n\n")
                time.sleep(0.3)
            self._end_stream()
        elif path == "/_cookies":
            self._send(200, b"ok", ctype="text/plain", headers=[
                ("Set-Cookie", "a=1; Path=/"), ("Set-Cookie", "b=2; Path=/"),
                ("X-Hop", "secret"), ("Connection", "close, X-Hop"),
            ])
        elif path == "/_echo":
            self._send(200, json.dumps({
                "method": self.command,
                "query": query,
                "headers": {k.lower(): v for k, v in self.headers.items()},
                "body_len": len(body),
                "body_sha256": hashlib.sha256(body).hexdigest(),
            }).encode())
        elif path.startswith("/_status/"):
            code = int(path.rsplit("/", 1)[1])
            self._send(code, json.dumps({"code": code}).encode())
        elif path == "/_gzip":
            if "gzip" in (self.headers.get("Accept-Encoding") or ""):
                self._send(200, gzip.compress(GZIP_PAYLOAD), ctype="text/plain", headers=[("Content-Encoding", "gzip")])
            else:
                self._send(200, GZIP_PAYLOAD, ctype="text/plain")
        elif path == "/_stall":
            self._start_stream(ctype="application/octet-stream")
            self._chunk(b"first")
            time.sleep(30)  # 以降は無通信のまま固まる上流
        else:
            self._send(404, json.dumps({"error": "not found"}).encode())


def start_mock(port):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", port), MockHandler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def make_ssh_shim(directory):
    """常に成功する偽の ssh を作る（Python版をモックで動かすため）"""
    os.makedirs(directory, exist_ok=True)
    path = os.path.join(directory, "ssh")
    with open(path, "w") as f:
        f.write("#!/bin/sh\necho ok\n")
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    print(f"作成しました: {path}")
    print(f"使い方: PATH={directory}:$PATH python3 gpu_pc_relay_server.py --config config.yaml")


# ============================================================
# 実行
# ============================================================

def run_tests(c, groups, only):
    counts = {"PASS": 0, "FAIL": 0, "WARN": 0, "SKIP": 0}
    for group, name, fn in TESTS:
        if group not in groups:
            continue
        if only and not any(s in name for s in only):
            continue
        t0 = time.time()
        label, detail = "PASS", None
        try:
            fn(c)
        except Fail as e:
            label, detail = "FAIL", str(e)
        except Warn as e:
            label, detail = "WARN", str(e)
        except Skip as e:
            label, detail = "SKIP", str(e)
        except Exception as e:  # noqa: BLE001
            label, detail = "FAIL", f"{type(e).__name__}: {e}"
        counts[label] += 1
        color = {"PASS": "32", "FAIL": "31", "WARN": "33", "SKIP": "36"}[label]
        print(f"{paint(f'[{label}]', color)} {group}/{name} ({time.time() - t0:.2f}s)")
        if detail:
            print(f"       {detail}")
        sys.stdout.flush()
    return counts


def main():
    p = argparse.ArgumentParser(description="リレーサーバー動作テスト（Python版・Go版 共通）",
                                formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog="詳しい使い方はこのファイルの先頭のコメントを参照してください。")
    p.add_argument("--url", default="http://localhost:8081", help="リレーのURL")
    p.add_argument("--key", default=os.environ.get("RELAY_API_KEY", ""), help="リレーの認証キー (relay.api_key)")
    p.add_argument("--model", default=None, help="チャットに使うモデル名（省略時は一覧の先頭）")
    p.add_argument("--models-path", default="/v1/models", help="モデル一覧のパス")
    p.add_argument("--chat-path", default="/v1/chat/completions", help="チャット補完のパス")
    p.add_argument("--timeout", type=float, default=120, help="通常のリクエストのタイムアウト秒")
    p.add_argument("--wake-timeout", type=float, default=150, help="起床を伴うリクエストのタイムアウト秒")
    p.add_argument("--sleep-timeout", type=float, default=200, help="/sleep のタイムアウト秒")
    p.add_argument("--power", action="store_true", help="スリープ→自動起床のテストも行う（実機が実際に寝ます）")
    p.add_argument("--mock-port", type=int, default=None, help="モックGPU APIを起動するポート（リレーをそちらへ向けておく）")
    p.add_argument("--idle-timeout", type=float, default=None, help="（モック）リレーの request_timeout と同じ秒数。固まった上流の打ち切りを確認")
    p.add_argument("--expect-upstream-auth", default=None, help='（モック）上流が受け取るべき Authorization。例: "Bearer gpukey" / none')
    p.add_argument("--only", default=None, help="テスト名に含まれる文字列で絞り込む（カンマ区切り）")
    p.add_argument("--make-ssh-shim", metavar="DIR", help="Python版をモックで動かすための偽sshを作って終了")
    args = p.parse_args()

    if args.make_ssh_shim:
        make_ssh_shim(args.make_ssh_shim)
        return 0

    c = Client(args)

    if c.mock:
        start_mock(args.mock_port)
        print(f"モックGPU APIを 127.0.0.1:{args.mock_port} で起動しました")

    # 接続確認と、リレーの認証が有効かどうかの判定
    try:
        c.request("GET", "/health", auth=False, timeout=10)
        r = c.request("GET", "/status", auth=False, timeout=10)
    except OSError as e:
        print(f"リレーに接続できません ({args.url}): {e}", file=sys.stderr)
        return 2
    c.auth_enabled = r.status == 401
    if c.auth_enabled and not c.key:
        print("リレーは認証が有効です。--key で relay.api_key を指定してください。", file=sys.stderr)
        return 2
    if not c.auth_enabled and c.key:
        print("注意: リレーの認証が無効です（--key は使われません）")

    groups = {"relay", "proxy"}
    if c.mock:
        groups.add("mock")
        if c.mock and args.power:
            print("注意: モックでは --power のテストは行いません（実機が必要）")
    elif args.power:
        groups.add("power")
        print("注意: --power が指定されたため、GPU PCを実際にスリープさせます")
    only = [s.strip() for s in args.only.split(",")] if args.only else None

    print(f"対象: {args.url}  グループ: {', '.join(sorted(groups))}\n")
    counts = run_tests(c, groups, only)
    print("\n" + "  ".join(f"{k}={v}" for k, v in counts.items()))
    return 1 if counts["FAIL"] else 0


if __name__ == "__main__":
    sys.exit(main())
