#include "voicegenie_wire.h"

#include <string.h>

static size_t put_varint(uint8_t *out, size_t pos, size_t cap, uint64_t value)
{
    do {
        if (pos >= cap) {
            return 0;
        }
        uint8_t byte = (uint8_t)(value & 0x7fu);
        value >>= 7;
        if (value) {
            byte |= 0x80;
        }
        out[pos++] = byte;
    } while (value);
    return pos;
}

static size_t put_bytes_field(uint8_t *out, size_t pos, size_t cap,
                              uint32_t field_number, const void *data, size_t len)
{
    if (len > 0 && data == NULL) {
        return 0;
    }
    pos = put_varint(out, pos, cap, ((uint64_t)field_number << 3) | 2u);
    if (!pos) {
        return 0;
    }
    pos = put_varint(out, pos, cap, len);
    if (!pos) {
        return 0;
    }
    if (len > cap - pos) {
        return 0;
    }
    if (len) {
        memcpy(out + pos, data, len);
        pos += len;
    }
    return pos;
}

static size_t put_string_field(uint8_t *out, size_t pos, size_t cap,
                               uint32_t field_number, const char *value)
{
    if (value == NULL) {
        return pos;
    }
    return put_bytes_field(out, pos, cap, field_number, value, strlen(value));
}

size_t vg_wire_encode_request(const vg_wire_request_t *req, uint8_t *out, size_t out_cap)
{
    if (!req || !out || out_cap == 0 || !req->event) {
        return 0;
    }
    const char *payload = req->payload ? req->payload : "{}";
    size_t pos = 0;

    pos = put_string_field(out, pos, out_cap, 2, req->appkey);
    if (!pos) {
        return 0;
    }
    pos = put_string_field(out, pos, out_cap, 3, req->namespace_name);
    if (!pos) {
        return 0;
    }
    pos = put_string_field(out, pos, out_cap, 5, req->event);
    if (!pos) {
        return 0;
    }
    pos = put_string_field(out, pos, out_cap, 6, payload);
    if (!pos) {
        return 0;
    }
    if (req->data && req->data_len) {
        pos = put_bytes_field(out, pos, out_cap, 7, req->data, req->data_len);
        if (!pos) {
            return 0;
        }
    }
    if (req->task_id && req->task_id[0]) {
        pos = put_string_field(out, pos, out_cap, 8, req->task_id);
        if (!pos) {
            return 0;
        }
    }
    if (req->has_seq_id) {
        pos = put_varint(out, pos, out_cap, (9u << 3) | 0u);
        if (!pos) {
            return 0;
        }
        pos = put_varint(out, pos, out_cap, req->seq_id);
        if (!pos) {
            return 0;
        }
    }
    return pos;
}

static bool read_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *value)
{
    uint64_t result = 0;
    unsigned shift = 0;
    while (*pos < len && shift < 70) {
        uint8_t byte = buf[(*pos)++];
        result |= (uint64_t)(byte & 0x7fu) << shift;
        if (!(byte & 0x80u)) {
            *value = result;
            return true;
        }
        shift += 7;
    }
    return false;
}

static void copy_field_text(char *dst, size_t dst_cap, const uint8_t *src, size_t len)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    size_t n = len < dst_cap - 1 ? len : dst_cap - 1;
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

int vg_wire_decode_response(const uint8_t *buf, size_t len, vg_wire_message_t *out)
{
    if (!out || (len && !buf)) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    size_t pos = 0;

    while (pos < len) {
        uint64_t key = 0;
        if (!read_varint(buf, len, &pos, &key)) {
            return -1;
        }
        uint32_t field = (uint32_t)(key >> 3);
        uint32_t wire = (uint32_t)(key & 7u);
        if (field == 0) {
            return -1;
        }

        uint64_t var_value = 0;
        const uint8_t *value = NULL;
        size_t value_len = 0;

        switch (wire) {
        case 0:
            if (!read_varint(buf, len, &pos, &var_value)) {
                return -1;
            }
            break;
        case 1:
            if (len - pos < 8) {
                out->truncated = true;
                return 0;
            }
            value = buf + pos;
            value_len = 8;
            pos += 8;
            break;
        case 2: {
            uint64_t raw_len = 0;
            if (!read_varint(buf, len, &pos, &raw_len)) {
                return -1;
            }
            if (raw_len > SIZE_MAX || raw_len > len - pos) {
                out->truncated = true;
                return 0;
            }
            value = buf + pos;
            value_len = (size_t)raw_len;
            pos += value_len;
            break;
        }
        case 5:
            if (len - pos < 4) {
                out->truncated = true;
                return 0;
            }
            value = buf + pos;
            value_len = 4;
            pos += 4;
            break;
        default:
            return -1;
        }

        switch (field) {
        case 1:
            if (wire == 2) {
                copy_field_text(out->task_id, sizeof(out->task_id), value, value_len);
            }
            break;
        case 2:
            if (wire == 2) {
                copy_field_text(out->message_id, sizeof(out->message_id), value, value_len);
            }
            break;
        case 3:
            if (wire == 2) {
                copy_field_text(out->namespace_name, sizeof(out->namespace_name), value, value_len);
            }
            break;
        case 4:
            if (wire == 2) {
                copy_field_text(out->event, sizeof(out->event), value, value_len);
            }
            break;
        case 5:
            if (wire == 0) {
                out->status_code = (int32_t)var_value;
            }
            break;
        case 6:
            if (wire == 2) {
                copy_field_text(out->status_text, sizeof(out->status_text), value, value_len);
            }
            break;
        case 7:
            if (wire == 2) {
                out->payload = value;
                out->payload_len = value_len;
            }
            break;
        case 8:
            if (wire == 2) {
                out->data = value;
                out->data_len = value_len;
            }
            break;
        case 9:
            if (wire == 0) {
                out->seq_id = var_value;
                out->has_seq_id = true;
            }
            break;
        default:
            break;
        }
    }
    return 0;
}
