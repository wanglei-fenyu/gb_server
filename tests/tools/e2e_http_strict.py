#!/usr/bin/env python3
"""186 真实环境的 HTTP 严格解析与登录限流 E2E（只读/幂等，不修改业务状态）。"""
import json
import os
import socket
import sys
import time
import urllib.request
import urllib.error

# 默认针对 186 环境；可用 GB_E2E_DB_HTTP="host:port" / GB_E2E_LOGIN="http://host:port" 覆盖。
_db = os.environ.get("GB_E2E_DB_HTTP", "192.168.31.186:20100")
DB_HTTP = (_db.rsplit(":", 1)[0], int(_db.rsplit(":", 1)[1]))
LOGIN = os.environ.get("GB_E2E_LOGIN", "http://127.0.0.1:18500")

failures = 0


def report(ok, msg):
    global failures
    print(("  PASS  " if ok else "  FAIL  ") + msg)
    if not ok:
        failures += 1


def raw_http(req: bytes, timeout=2.0):
    """发送原始请求，读取响应；返回 (response_bytes, closed_within_1s)。"""
    s = socket.create_connection(DB_HTTP, timeout=timeout)
    s.settimeout(timeout)
    try:
        s.sendall(req)
        chunks = []
        while True:
            try:
                d = s.recv(4096)
            except socket.timeout:
                break
            if not d:
                break
            chunks.append(d)
            if b"\r\n\r\n" in b"".join(chunks):
                # 有响应头；若足够判断即可跳出并稍后验证关闭
                break
        resp = b"".join(chunks)
        closed = False
        s.settimeout(1.0)
        try:
            rest = s.recv(64)
            closed = rest == b""
        except socket.timeout:
            closed = False
        except OSError:
            closed = True
        return resp, closed
    finally:
        try:
            s.close()
        except OSError:
            pass


def status_of(resp: bytes) -> str:
    try:
        return resp.split(b"\r\n", 1)[0].decode("ascii", "replace")
    except Exception:
        return ""


print("[A] HTTP 严格解析（db_server HTTP 端口 20100）")

# 合法请求对照
body = json.dumps({"username": "no_such_user_e2e", "password": "wrong_pass_123"}).encode()
resp, _ = raw_http(
    b"POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
    b"Content-Length: " + str(len(body)).encode() + b"\r\nConnection: close\r\n\r\n" + body
)
report(b"HTTP/1.1" in resp, "合法 HTTP 请求得到响应: " + status_of(resp))

bad_cases = [
    ("CL+TE 并存",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"),
    ("重复/冲突 Content-Length",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n{}"),
    ("Content-Length 带符号",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Length: +2\r\n\r\n{}"),
    ("Content-Length 非数字",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\n{}"),
    ("Content-Length 尾随垃圾",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Length: 2x\r\n\r\n{}"),
    ("Transfer-Encoding 非 chunked",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n"),
    ("chunk 大小非法（非十六进制）",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n"),
    ("chunk 数据后缺 CRLF",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nAXX\r\n0\r\n\r\n"),
    ("chunk 大小超限（20MB）",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n2000000\r\n"),
    ("无 CL/TE 却带 body",
     b"POST /api/login HTTP/1.1\r\nHost: x\r\n\r\n{}"),
]
for name, req in bad_cases:
    resp, closed = raw_http(req)
    st = status_of(resp)
    is_4xx = (" 400 " in st) or (" 413 " in st)
    report(is_4xx, f"{name}: 返回 4xx ({st or '无响应'})")
    report(b"HTTP/1.1" in resp and closed, f"{name}: 协议错误后关闭连接 (closed={closed})")

# 合法 chunked 请求应正常响应（验证未破坏正常 chunked）
chunk_body = (
    b"POST /api/login HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
    b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
    + hex(len(body))[2:].encode() + b"\r\n" + body + b"\r\n0\r\n\r\n"
)
resp, _ = raw_http(chunk_body)
report(b"HTTP/1.1" in resp, "合法 chunked 请求得到响应: " + status_of(resp))


def post(path, payload):
    req = urllib.request.Request(
        LOGIN + path,
        data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")


print("[B] 登录/注册入口限流与凭据规则（Go login 18500）")

st, b = post("/api/login", {"username": "ab", "password": "secret123"})
report(st == 401, f"短用户名被拒绝 (status={st})")
st, b = post("/api/login", {"username": "ral_rules_user", "password": "short"})
report(st == 401, f"短密码(5位)被拒绝 (status={st})")
st, b = post("/api/login", {"username": "ral_rules_user", "password": "good_pass_123"})
report(st != 401 or "invalid" in b.lower(), f"合法格式登录返回业务结果 (status={st})")

# 登录按用户名限流：同一用户名 10 次/分钟
got_429 = False
for i in range(14):
    st, _ = post("/api/login", {"username": "rl_login_user", "password": "wrong_pass_123"})
    if st == 429:
        got_429 = True
        break
report(got_429, f"登录限流触发 429（第 {i + 1} 次）")

# 注册按 IP 限流：10 次/分钟
got_429 = False
for i in range(14):
    st, _ = post("/api/register", {"username": "rl_reg_user", "password": "reg_pass_123"})
    if st == 429:
        got_429 = True
        break
report(got_429, f"注册限流触发 429（第 {i + 1} 次）")

print()
if failures:
    print(f"RESULT: FAIL ({failures} checks failed)")
    sys.exit(1)
print("RESULT: PASS (all HTTP strict / rate-limit checks passed)")
