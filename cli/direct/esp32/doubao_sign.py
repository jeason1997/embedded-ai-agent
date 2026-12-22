# -*- coding: utf-8 -*-
# Pure a_bogus signer for the ESP32 firmware. Imported on demand AFTER the TLS
# handshake and removed from sys.modules afterwards to keep the ESP32-C3 heap free.
import time

try:
    import uos as os
except ImportError:
    import os

API_PATH = "/samantha/chat/completion"
SIGN_METHOD = "pure"
USER_AGENT = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
              "(KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36")

B64_ALPHABET = "Dkdpgh4ZKsQB80/Mfvw36XI1R25-WUAlEi7NLboqYTOPuzmFjJnryx9HVGcaStCe="
S3_ALPHABET = "ckdp1h4ZKsUB80/Mfvw36XIgR25+WQAlEi7NLboqYTOPuzmFjJnryx9HVGDaStCe"
S4_ALPHABET = "Dkdpgh2ZmsQB80/MfvV36XI1R45-WUAlEixNLwoqYTOPuzKFjJnry79HbGcaStCe="
MSTOKEN_ALPHABET = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"


def _urandom(n):
    try:
        return os.urandom(n)
    except Exception:
        return bytes([int(time.time() * 1000) & 255 for _ in range(n)])


def _randbelow(n):
    # Randomness here only obfuscates the signature body; modulo bias is irrelevant.
    if n <= 1:
        return 0
    b = _urandom(2)
    return ((b[0] << 8) | b[1]) % n


def _now_ms():
    try:
        return time.time_ns() // 1000000
    except Exception:
        return int(time.time() * 1000)


def _uuid4():
    b = bytearray(_urandom(16))
    b[6] = (b[6] & 0x0F) | 0x40
    b[8] = (b[8] & 0x3F) | 0x80
    h = "".join("%02x" % x for x in b)
    return h[0:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:32]


def _hex(n):
    return "%02x" % (n & 255)


def fake_mstoken(length=172):
    if length <= 1:
        return ""
    b = _urandom(length - 1)
    return "".join(MSTOKEN_ALPHABET[x % len(MSTOKEN_ALPHABET)] for x in b) + "="


def _utf16_units(s):
    out = []
    for ch in s:
        cp = ord(ch)
        if cp > 0xFFFF:
            cp -= 0x10000
            out.append(0xD800 + (cp >> 10))
            out.append(0xDC00 + (cp & 0x3FF))
        else:
            out.append(cp)
    return out


def bytes_of(x):
    if isinstance(x, (list, tuple)):
        return [int(v) & 255 for v in x]
    if isinstance(x, (bytes, bytearray)):
        return [int(v) & 255 for v in x]
    s = "" if x is None else str(x)
    out = []
    for u in _utf16_units(s):
        hi = (u >> 8) & 255
        lo = u & 255
        if hi:
            out.extend([hi, lo])
        else:
            out.append(lo)
    return out


def _u32(x):
    return x & 0xFFFFFFFF


def _rotl(x, n):
    n %= 32
    if not n:
        return x & 0xFFFFFFFF
    return _u32((x << n) | (x >> (32 - n)))


def _sm3_p0(x):
    return x ^ _rotl(x, 9) ^ _rotl(x, 17)


def _sm3_p1(x):
    return x ^ _rotl(x, 15) ^ _rotl(x, 23)


def _hash_bytes(data):
    if data is None:
        return b""
    if isinstance(data, (bytes, bytearray)):
        return bytes(data)
    if isinstance(data, (list, tuple)):
        return bytes([int(v) & 255 for v in data])
    return str(data).encode("utf-8")


def sm3_digest(data):
    msg = bytearray(_hash_bytes(data))
    bit_len = len(msg) * 8
    msg.append(0x80)
    while len(msg) % 64 != 56:
        msg.append(0)
    for i in range(7, -1, -1):
        msg.append((bit_len >> (i * 8)) & 255)
    v = [0x7380166F, 0x4914B2B9, 0x172442D7, 0xDA8A0600,
         0xA96F30BC, 0x163138AA, 0xE38DEE4D, 0xB0FB0E4E]
    for off in range(0, len(msg), 64):
        w = []
        for i in range(0, 64, 4):
            w.append((msg[off + i] << 24) | (msg[off + i + 1] << 16) |
                     (msg[off + i + 2] << 8) | msg[off + i + 3])
        for j in range(16, 68):
            x = w[j - 16] ^ w[j - 9] ^ _rotl(w[j - 3], 15)
            w.append(_u32(_sm3_p1(x) ^ _rotl(w[j - 13], 7) ^ w[j - 6]))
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
        nv = [a, b, c, d, e, f, g, h]
        v = [_u32(v[i] ^ nv[i]) for i in range(8)]
    out = []
    for x in v:
        out.extend([(x >> 24) & 255, (x >> 16) & 255, (x >> 8) & 255, x & 255])
    return bytes(out)


def sm3_bytes(data):
    return list(sm3_digest(data))


def sm3_twice(data):
    return sm3_bytes(bytes(sm3_bytes(data)))


def rc4_long(key_bytes, data_bytes):
    key = bytes_of(key_bytes)
    data = bytes_of(data_bytes)
    s = [255 - i for i in range(256)]
    j = 0
    for i in range(256):
        j = (j + s[i] * j + key[i % len(key)]) & 255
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


def custom_base64(data, alphabet=B64_ALPHABET):
    out = []
    i = 0
    n = len(data)
    while n >= i + 3:
        v = ((data[i] & 255) << 16) | ((data[i + 1] & 255) << 8) | (data[i + 2] & 255)
        i += 3
        out.append(alphabet[(0xFC0000 & v) >> 18])
        out.append(alphabet[(0x3F000 & v) >> 12])
        out.append(alphabet[(0xFC0 & v) >> 6])
        out.append(alphabet[0x3F & v])
    if n - i > 0:
        v = ((data[i] & 255) << 16) | (((data[i + 1] & 255) << 8) if n > i + 1 else 0)
        out.append(alphabet[(0xFC0000 & v) >> 18])
        out.append(alphabet[(0x3F000 & v) >> 12])
        out.append(alphabet[(0xFC0 & v) >> 6] if n > i + 1 else "=")
        out.append("=")
    return "".join(out)


def ob4(pair, mode=0):
    p = bytes_of(pair)
    lo = _randbelow(65535) & 255
    hi = (_randbelow(65535) >> 8) & 255
    if mode == 1:
        hi = _randbelow(40)
    x0 = p[0] if len(p) > 0 else 0
    x1 = p[1] if len(p) > 1 else 0
    return [(lo & 170) | (x0 & 85), (lo & 85) | (x0 & 170),
            (hi & 170) | (x1 & 85), (hi & 85) | (x1 & 170)]


def ob_chunk3(data):
    a = bytes_of(data)
    out = []
    i = 0
    n = len(a)
    while i < n:
        if i + 2 < n:
            r = _randbelow(1000) & 255
            x0, x1, x2 = a[i], a[i + 1], a[i + 2]
            out.extend([(r & 145) | (x0 & 110), (r & 66) | (x1 & 189),
                        (r & 44) | (x2 & 211), (x0 & 145) | (x1 & 66) | (x2 & 44)])
            i += 3
        else:
            out.append(a[i] & 255)
            i += 1
            if i < n and a[i]:
                out.append(a[i] & 255)
            i += 1
    return out


def env_base64(envcode, ubcode, ua):
    key = chr((envcode // 256) & 255) + chr(envcode % 256) + chr(ubcode % 256)
    return custom_base64(rc4_long(key, ua), S3_ALPHABET)


def _byte_at(n, k):
    d = 1
    for _ in range(k):
        d *= 256
    return int(n // d) & 255


def long_a_bogus(query_string, body, opts=None):
    opts = opts or {}
    ua = opts.get("userAgent") or USER_AGENT
    page_id = 26930
    aid = 497858
    now = int(opts.get("now", _now_ms()))
    envcode = 129
    ubcode = 14
    env_obj = [0, 0, 0, 0, 79]
    salt = "dhzx"
    qh = sm3_twice(str(query_string or "") + salt)
    bh = sm3_twice(str(body or "") + salt)
    eh = sm3_bytes(env_base64(envcode, ubcode, ua))
    ink = now - 1
    day = int((_now_ms() - 1721836800000) / 1000 / 60 / 60 / 24 / 14)
    perf = 6
    delta = 3
    t = now
    time_bytes = [_byte_at(t, i) for i in range(6)]
    ink_bytes = [_byte_at(ink, i) for i in range(6)]
    aid_bytes = [_byte_at(aid, i) for i in range(4)]
    page_bytes = [_byte_at(page_id, i) for i in range(4)]
    env_code_bytes = [envcode & 255, (envcode >> 8) & 255]
    env4 = 79
    env_bytes = [env4 & 255, (env4 >> 8) & 255, 0, 0, 0, 0]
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
    screen_str = "0|0|0|0|1440|900|1440|900|MacIntel"
    screen_bytes = bytes_of(screen_str)
    screen_len = len(screen_bytes)
    comma_bytes = bytes_of(str((t + 3) & 255) + ",")
    comma_len = len(comma_bytes)
    vbytes = [1, 0, 0, 0, 129, 4, 170, 84]
    xorv = 0
    for b in vbytes:
        xorv ^= b
    mix = [41, day, perf, delta] + time_bytes + env_code_bytes + [3] + env_bytes + ub_bytes
    mix += [qh[9], qh[18], h51, bh[10], bh[19], h55, eh[11], eh[21], h59]
    mix += ink_bytes + page_bytes + aid_bytes
    mix += [screen_len & 255, (screen_len >> 8) & 255, comma_len & 255, (comma_len >> 8) & 255]
    for b in mix:
        xorv ^= int(b) & 255
    base50 = [
        time_bytes[5], ub_bytes[0], eh[11], ink_bytes[1], aid_bytes[2], time_bytes[0], page_bytes[3], ub_bytes[1],
        env_code_bytes[0], qh[18], env_bytes[0], 3, h51, page_bytes[1], delta, qh[9],
        ink_bytes[4], ub_bytes[3], time_bytes[1], aid_bytes[0], day, h55, time_bytes[2], page_bytes[2],
        h59, env_bytes[2], ink_bytes[2], ink_bytes[3], perf, aid_bytes[1], env_bytes[3], aid_bytes[3],
        eh[21], bh[10], env_bytes[4], env_bytes[1], time_bytes[4], page_bytes[0], bh[19], env_bytes[5],
        ink_bytes[5], ub_bytes[2], env_code_bytes[1], 41, ink_bytes[0], time_bytes[3],
        screen_len & 255, (screen_len >> 8) & 255, comma_len & 255, (comma_len >> 8) & 255,
    ]
    packet = [x & 255 for x in base50] + screen_bytes + comma_bytes + [xorv & 255]
    prefix = ob4([3, 82], 1)
    mid = ob_chunk3(packet)
    encrypted = rc4_long(chr(211), bytes_of(vbytes) + mid)
    return custom_base64(prefix + encrypted, S4_ALPHABET)


def _q_plus(s):
    s = str(s)
    out = []
    safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-~"
    for b in s.encode("utf-8"):
        ch = chr(b) if b < 128 else ""
        if ch and ch in safe:
            out.append(ch)
        elif ch == " ":
            out.append("+")
        else:
            out.append("%" + _hex(b).upper())
    return "".join(out)


def urlencode(params):
    parts = []
    for k in params:
        parts.append(_q_plus(k) + "=" + _q_plus(params[k]))
    return "&".join(parts)


def build_params(session):
    p = session.get("params") or {}
    ms = p.get("msToken") or (session.get("cookies") or {}).get("msToken") or fake_mstoken()
    return {
        "aid": "497858",
        "device_id": p.get("device_id", ""),
        "device_platform": "web",
        "language": "zh",
        "pc_version": p.get("pc_version") or "3.17.3",
        "pkg_type": "release_version",
        "real_aid": "497858",
        "region": "CN",
        "samantha_web": "1",
        "sys_region": "CN",
        "tea_uuid": p.get("tea_uuid", "") or p.get("web_id", ""),
        "use-olympus-account": "1",
        "version_code": "20800",
        "web_id": p.get("web_id", ""),
        "web_tab_id": p.get("web_tab_id", "") or _uuid4(),
        "msToken": ms,
    }


def build_path(session, body_json):
    params = build_params(session)
    query = urlencode(params)
    if SIGN_METHOD == "b3" or session.get("method") == "b3":
        return API_PATH + "?" + query
    ua = session.get("user_agent") or USER_AGENT
    ab = long_a_bogus(query, body_json, {"userAgent": ua})
    return API_PATH + "?" + query + "&a_bogus=" + _q_plus(ab)
