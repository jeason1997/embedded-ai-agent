# -*- coding: utf-8 -*-
"""Standalone pure-Python `a_bogus` signer for Doubao's /samantha/chat/completion.

The algorithm follows the publicly documented reverse-engineering notes of the
ByteDance `a_bogus` signer (SM3 + RC4 + obfuscation + custom base64).  It is an
independent implementation; no browser, Node.js or JS runtime is required.

NOT official and NOT guaranteed to survive server-side changes.  Use only with
your own account and in accordance with the service terms.
"""
from __future__ import annotations

import hashlib
import json
import os
import random
import time
from urllib.parse import parse_qsl, urlencode, urlsplit, urlunsplit

USER_AGENT = (
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36"
)
DEFAULT_ORIGIN = "https://www.doubao.com"
B64_ALPHABET = "Dkdpgh4ZKsQB80/Mfvw36XI1R25-WUAlEi7NLboqYTOPuzmFjJnryx9HVGcaStCe="
S3_ALPHABET = "ckdp1h4ZKsUB80/Mfvw36XIgR25+WQAlEi7NLboqYTOPuzmFjJnryx9HVGDaStCe"
S4_ALPHABET = "Dkdpgh2ZmsQB80/MfvV36XI1R45-WUAlEixNLwoqYTOPuzKFjJnry79HbGcaStCe="
MSTOKEN_ALPHABET = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"


def fake_mstoken(length: int = 172) -> str:
    if length <= 1:
        return ""
    rnd = os.urandom(length - 1)
    return "".join(MSTOKEN_ALPHABET[b % len(MSTOKEN_ALPHABET)] for b in rnd) + "="


def build_url_params(device_id: str = "", web_id: str = "", tea_uuid: str = "",
                     web_tab_id: str = "", ms_token: str = "",
                     pc_version: str = "3.17.3") -> dict:
    """Query params for the pure-signed request (order matters for the signature)."""
    return {
        "aid": "497858",
        "device_id": device_id,
        "device_platform": "web",
        "language": "zh",
        "pc_version": pc_version,
        "pkg_type": "release_version",
        "real_aid": "497858",
        "region": "CN",
        "samantha_web": "1",
        "sys_region": "CN",
        "tea_uuid": tea_uuid,
        "use-olympus-account": "1",
        "version_code": "20800",
        "web_id": web_id,
        "web_tab_id": web_tab_id,
        "msToken": ms_token or fake_mstoken(),
    }


# ---------------------------------------------------------------------------
# SM3 (GB/T 32905-2016)
# ---------------------------------------------------------------------------

def _u32(x: int) -> int:
    return x & 0xFFFFFFFF


def _rotl(x: int, n: int) -> int:
    n %= 32
    return _u32((x << n) | (x >> (32 - n))) if n else _u32(x)


def _sm3_p0(x: int) -> int:
    return x ^ _rotl(x, 9) ^ _rotl(x, 17)


def _sm3_p1(x: int) -> int:
    return x ^ _rotl(x, 15) ^ _rotl(x, 23)


def _to_bytes_for_hash(x) -> bytes:
    if x is None:
        return b""
    if isinstance(x, bytes):
        return x
    if isinstance(x, bytearray):
        return bytes(x)
    if isinstance(x, (list, tuple)):
        return bytes(int(v) & 255 for v in x)
    return str(x).encode("utf-8")


def sm3_digest(data) -> bytes:
    msg = bytearray(_to_bytes_for_hash(data))
    bit_len = len(msg) * 8
    msg.append(0x80)
    while len(msg) % 64 != 56:
        msg.append(0)
    msg.extend(bit_len.to_bytes(8, "big"))
    v = [0x7380166F, 0x4914B2B9, 0x172442D7, 0xDA8A0600,
         0xA96F30BC, 0x163138AA, 0xE38DEE4D, 0xB0FB0E4E]
    for off in range(0, len(msg), 64):
        block = msg[off:off + 64]
        w = [int.from_bytes(block[i:i + 4], "big") for i in range(0, 64, 4)]
        for j in range(16, 68):
            w.append(_u32(_sm3_p1(w[j - 16] ^ w[j - 9] ^ _rotl(w[j - 3], 15)) ^ _rotl(w[j - 13], 7) ^ w[j - 6]))
        w1 = [_u32(w[j] ^ w[j + 4]) for j in range(64)]
        a, b, c, d, e, f, g, h = v
        for j in range(64):
            tj = 0x79CC4519 if j <= 15 else 0x7A879D8A
            ss1 = _rotl(_u32(_rotl(a, 12) + e + _rotl(tj, j)), 7)
            ss2 = ss1 ^ _rotl(a, 12)
            if j <= 15:
                ff = a ^ b ^ c
                gg = e ^ f ^ g
            else:
                ff = (a & b) | (a & c) | (b & c)
                gg = (e & f) | ((~e) & g)
            tt1 = _u32(ff + d + ss2 + w1[j])
            tt2 = _u32(gg + h + ss1 + w[j])
            d = c
            c = _rotl(b, 9)
            b = a
            a = tt1
            h = g
            g = _rotl(f, 19)
            f = e
            e = _sm3_p0(tt2)
        v = [_u32(x ^ y) for x, y in zip(v, [a, b, c, d, e, f, g, h])]
    return b"".join(x.to_bytes(4, "big") for x in v)


def md5_hex(data) -> str:
    if data is None:
        return "f" * 32
    return hashlib.md5(_to_bytes_for_hash(data)).hexdigest()


def sm3_bytes(data) -> list:
    return list(sm3_digest(data))


def sm3_twice(data) -> list:
    return sm3_bytes(bytes(sm3_bytes(data)))


def bytes_of(x) -> list:
    if isinstance(x, (list, tuple)):
        return [int(v) & 255 for v in x]
    if isinstance(x, (bytes, bytearray, memoryview)):
        return [int(v) & 255 for v in bytes(x)]
    s = str("" if x is None else x)
    raw = s.encode("utf-16-be", errors="surrogatepass")
    out = []
    for i in range(0, len(raw), 2):
        hi, lo = raw[i], raw[i + 1]
        if hi:
            out.extend([hi, lo])
        else:
            out.append(lo)
    return out


def hex_to_bytes(hex_str: str) -> list:
    return [int(hex_str[i:i + 2], 16) & 255 for i in range(0, len(hex_str), 2)]


def rc4(key_byte: int, plaintext: list) -> list:
    key = chr(key_byte & 255)
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + ord(key[i % len(key)])) & 255
        s[i], s[j] = s[j], s[i]
    a = 0
    j = 0
    out = []
    for b in plaintext:
        a = (a + 1) & 255
        j = (j + s[a]) & 255
        s[a], s[j] = s[j], s[a]
        out.append((int(b) ^ s[(s[a] + s[j]) & 255]) & 255)
    return out


def rc4_long(key_bytes, data_bytes) -> list:
    key = bytes_of(key_bytes)
    data = bytes_of(data_bytes)
    s = [255 - i for i in range(256)]
    j = 0
    for i in range(256):
        j = (j + (s[i] * j) + key[i % len(key)]) & 255
        s[i], s[j] = s[j], s[i]
    a = 0
    j = 0
    out = []
    for b in data:
        a = (a + 1) & 255
        j = (j + s[a]) & 255
        s[a], s[j] = s[j], s[a]
        out.append((b ^ s[(s[a] + s[j]) & 255]) & 255)
    return out


def custom_base64(data: list, alphabet: str = B64_ALPHABET) -> str:
    out = []
    i = 0
    while len(data) >= i + 3:
        n = ((data[i] & 255) << 16) | ((data[i + 1] & 255) << 8) | (data[i + 2] & 255)
        i += 3
        out.append(alphabet[(0xFC0000 & n) >> 18])
        out.append(alphabet[(0x3F000 & n) >> 12])
        out.append(alphabet[(0xFC0 & n) >> 6])
        out.append(alphabet[0x3F & n])
    if len(data) - i > 0:
        n = ((data[i] & 255) << 16) | (((data[i + 1] & 255) << 8) if len(data) > i + 1 else 0)
        out.append(alphabet[(0xFC0000 & n) >> 18])
        out.append(alphabet[(0x3F000 & n) >> 12])
        out.append(alphabet[(0xFC0 & n) >> 6] if len(data) > i + 1 else "=")
        out.append("=")
    return "".join(out)


def md5_hex_of_hex_bytes(hex_str: str) -> str:
    return md5_hex(bytes(hex_to_bytes(hex_str)))


def _randbelow(n: int) -> int:
    # CPython: same call shape as the reference notes (allows deterministic tests by seeding random).
    return random.randrange(n)


def ob4(pair, mode: int = 0) -> list:
    p = bytes_of(pair)
    lo = _randbelow(65535) & 255
    hi = (_randbelow(65535) >> 8) & 255
    if mode == 1:
        hi = _randbelow(40)
    x0 = p[0] if len(p) > 0 else 0
    x1 = p[1] if len(p) > 1 else 0
    return [(lo & 170) | (x0 & 85), (lo & 85) | (x0 & 170), (hi & 170) | (x1 & 85), (hi & 85) | (x1 & 170)]


def ob_chunk3(data) -> list:
    a = bytes_of(data)
    out = []
    i = 0
    while i < len(a):
        if i + 2 < len(a):
            r = _randbelow(1000) & 255
            x0, x1, x2 = a[i], a[i + 1], a[i + 2]
            out.extend([(r & 145) | (x0 & 110), (r & 66) | (x1 & 189), (r & 44) | (x2 & 211), (x0 & 145) | (x1 & 66) | (x2 & 44)])
            i += 3
        else:
            out.append(a[i] & 255)
            i += 1
            if i < len(a) and a[i]:
                out.append(a[i] & 255)
            i += 1
    return out


def env_base64(envcode: int, ubcode: int, ua: str) -> str:
    key = chr((envcode // 256) & 255) + chr(envcode % 256) + chr(ubcode % 256)
    return custom_base64(rc4_long(key, ua), S3_ALPHABET)


def parse_version_bytes(version: str) -> list:
    if version == "1.0.1.20-alpha.14":
        return [1, 0, 0, 0, 129, 4, 170, 84]
    if version == "1.0.1.20-alpha.13":
        return [1, 0, 0, 0, 129, 4, 170, 78]
    parts = [int(x) if x.isdigit() else 0 for x in str(version or "").split(".")]
    while len(parts) < 5:
        parts.append(0)
    return [parts[0] & 255, parts[1] & 255, parts[2] & 255, parts[3] & 255, 129, 4, 170, (parts[4] * 6) & 255]


def _byte_at(n: int, k: int) -> int:
    return int(n // (256 ** k)) & 255


def long_a_bogus(query_string: str, body: str, opts: dict | None = None) -> str:
    opts = opts or {}
    ua = opts.get("userAgent") or USER_AGENT
    page_id = int(opts.get("pageId", 26930))
    aid = int(opts.get("aid", 497858))
    version = opts.get("sdkVersion") or "1.0.1.20-alpha.14"
    now = int(opts.get("now", int(time.time() * 1000)))
    envcode = int(opts.get("envcode", 129))
    ubcode = int(opts.get("ubcode", 14))
    env_obj = opts.get("envObj") or [0, 0, 0, 0, 79]
    salt = "dhzx"

    qh = sm3_twice(str(query_string or "") + salt)
    bh = sm3_twice(str(body or "") + salt)
    env_str = env_base64(envcode, ubcode, ua)
    eh = sm3_bytes(env_str)
    ink = int(opts.get("ink", now - 1))
    day = int((int(time.time() * 1000) - 1721836800000) / 1000 / 60 / 60 / 24 / 14)
    perf = int(opts.get("perf", 6))
    delta = int(opts.get("delta", 3))
    t = now

    time_bytes = [_byte_at(t, i) for i in range(6)]
    ink_bytes = [_byte_at(ink, i) for i in range(6)]
    aid_bytes = [_byte_at(aid, i) for i in range(4)]
    page_bytes = [_byte_at(page_id, i) for i in range(4)]
    env_code_bytes = [envcode & 255, (envcode >> 8) & 255]
    env4 = int(env_obj[4] or 0)
    env_bytes = [env4 & 255, (env4 >> 8) & 255, int(env_obj[0] or 0), int(env_obj[1] or 0), int(env_obj[2] or 0), int(env_obj[3] or 0)]
    ub_bytes = [ubcode & 255, (ubcode >> 8) & 255, (ubcode >> 16) & 255, (ubcode >> 24) & 255]

    h51 = qh[3]
    while h51 == 11:
        h51 = 12
    if env4 & 2:
        h51 = 11
    h55 = bh[4]
    while h55 == 8:
        h55 = 9
    if env4 & 4:
        h55 = 8
    h59 = eh[5]
    while h59 == 12:
        h59 = 13
    if env4 & 8:
        h59 = 12

    screen_str = (
        f"{opts.get('innerWidth', 0)}|{opts.get('innerHeight', 0)}|"
        f"{opts.get('outerWidth', 0)}|{opts.get('outerHeight', 0)}|"
        f"{opts.get('availWidth', 1440)}|{opts.get('availHeight', 900)}|"
        f"{opts.get('sizeWidth', 1440)}|{opts.get('sizeHeight', 900)}|"
        f"{opts.get('platform', 'MacIntel')}"
    )
    screen_bytes = bytes_of(screen_str)
    screen_len = len(screen_bytes)
    comma_str = f"{(t + 3) & 255},"
    comma_bytes = bytes_of(comma_str)
    comma_len = len(comma_bytes)
    vbytes = parse_version_bytes(version)

    xorv = 0
    for b in vbytes:
        xorv ^= b
    for b in [41, day, perf, delta, *time_bytes, *env_code_bytes, 3, *env_bytes, *ub_bytes, qh[9], qh[18], h51, bh[10], bh[19], h55, eh[11], eh[21], h59, *ink_bytes, *page_bytes, *aid_bytes, screen_len & 255, (screen_len >> 8) & 255, comma_len & 255, (comma_len >> 8) & 255]:
        xorv ^= int(b) & 255

    base50 = [
        time_bytes[5], ub_bytes[0], eh[11], ink_bytes[1], aid_bytes[2], time_bytes[0], page_bytes[3], ub_bytes[1],
        env_code_bytes[0], qh[18], env_bytes[0], 3, h51, page_bytes[1], delta, qh[9],
        ink_bytes[4], ub_bytes[3], time_bytes[1], aid_bytes[0], day, h55, time_bytes[2], page_bytes[2],
        h59, env_bytes[2], ink_bytes[2], ink_bytes[3], perf, aid_bytes[1], env_bytes[3], aid_bytes[3],
        eh[21], bh[10], env_bytes[4], env_bytes[1], time_bytes[4], page_bytes[0], bh[19], env_bytes[5],
        ink_bytes[5], ub_bytes[2], env_code_bytes[1], 41, ink_bytes[0], time_bytes[3], screen_len & 255, screen_len >> 8, comma_len & 255, comma_len >> 8,
    ]
    packet = [x & 255 for x in base50] + screen_bytes + comma_bytes + [xorv & 255]
    prefix = ob4([3, 82], 1)
    mid = ob_chunk3(packet)
    encrypted = rc4_long(chr(211), bytes_of(vbytes) + mid)
    return custom_base64(prefix + encrypted, S4_ALPHABET)


def canonical_url_and_query(url: str) -> tuple[str, str]:
    parts = urlsplit(url)
    if not parts.scheme:
        parts = urlsplit(DEFAULT_ORIGIN.rstrip("/") + "/" + url.lstrip("/"))
    pairs = [(k, v) for k, v in parse_qsl(parts.query, keep_blank_values=True) if k != "a_bogus"]
    query = urlencode(pairs)
    clean_url = urlunsplit((parts.scheme, parts.netloc, parts.path, query, ""))
    return clean_url, query


def sign_url(base_url: str, params: dict, body_json: str, user_agent: str = USER_AGENT, **sign_options) -> tuple[str, str]:
    """Return (signed_url, a_bogus) for a POST with the exact body_json string."""
    unsigned = f"{base_url}?{urlencode(params)}"
    clean_url, query = canonical_url_and_query(unsigned)
    opts = {"userAgent": user_agent}
    opts.update(sign_options)
    a_bogus = long_a_bogus(query, body_json, opts)
    sep = "&" if urlsplit(clean_url).query else "?"
    return f"{clean_url}{sep}{urlencode({'a_bogus': a_bogus})}", a_bogus


def sign_body(base_url: str, params: dict, body: dict, user_agent: str = USER_AGENT, **sign_options) -> tuple[str, str, str]:
    body_json = json.dumps(body, ensure_ascii=False, separators=(",", ":"))
    signed_url, ab = sign_url(base_url, params, body_json, user_agent=user_agent, **sign_options)
    return signed_url, body_json, ab
