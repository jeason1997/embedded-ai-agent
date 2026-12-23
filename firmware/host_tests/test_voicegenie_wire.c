#include "voicegenie_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", name);
        failures++;
    } else {
        printf("ok: %s\n", name);
    }
}

static size_t from_hex(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = strlen(hex);
    if (n & 1 || n / 2 > cap) {
        return 0;
    }
    for (size_t i = 0; i < n; i += 2) {
        unsigned int v = 0;
        if (sscanf(hex + i, "%2x", &v) != 1) {
            return 0;
        }
        out[i / 2] = (uint8_t)v;
    }
    return n / 2;
}

static void to_hex(const uint8_t *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 15];
    }
    out[len * 2] = '\0';
}

int main(void)
{
    uint8_t buf[1024];
    char hex[2049];

    vg_wire_request_t req = {
        .appkey = "GOqQpfo1fO7slHv8",
        .namespace_name = "VoiceGenie",
        .event = "StartTask",
        .payload = NULL,
    };
    size_t n = vg_wire_encode_request(&req, buf, sizeof(buf));
    to_hex(buf, n, hex);
    const char *want_start =
        "1210474f715170666f31664f37736c4876381a0a566f69636547656e69652a0953746172745461736b32027b7d";
    check(strcmp(hex, want_start) == 0, "StartTask matches live SDK frame byte-for-byte");

    const char *task = "7901805a-c549-4c58-832d-55144bb918af";
    vg_wire_request_t end = {
        .appkey = "GOqQpfo1fO7slHv8",
        .namespace_name = "VoiceGenie",
        .event = "EndASR",
        .payload = NULL,
        .task_id = task,
    };
    n = vg_wire_encode_request(&end, buf, sizeof(buf));
    to_hex(buf, n, hex);
    const char *want_end =
        "1210474f715170666f31664f37736c4876381a0a566f69636547656e69652a06456e6441535232027b7d422437393031383035612d633534392d346335382d383332642d353531343462623931386166";
    check(strcmp(hex, want_end) == 0, "EndASR with task_id matches live SDK frame");

    uint8_t audio[640];
    memset(audio, 0x5a, sizeof(audio));
    vg_wire_request_t frame = {
        .appkey = "GOqQpfo1fO7slHv8",
        .namespace_name = "VoiceGenie",
        .event = "TaskRequest",
        .payload = NULL,
        .data = audio,
        .data_len = sizeof(audio),
        .task_id = task,
        .seq_id = 1,
        .has_seq_id = true,
    };
    n = vg_wire_encode_request(&frame, buf, sizeof(buf));
    check(n == 730, "640-byte TaskRequest has the same 730-byte envelope as browser capture");
    check(buf[47] == 0x3a && buf[48] == 0x80 && buf[49] == 0x05 && buf[50] == 0x5a,
          "TaskRequest puts binary PCM in field 7");
    uint8_t small[16];
    check(vg_wire_encode_request(&frame, small, sizeof(small)) == 0,
          "encoder rejects an undersized output buffer");

    const char *task_started_hex =
        "0a2437393031383035612d633534392d346335382d383332642d353531343462623931386166"
        "122430343966636462312d393163612d346139642d393731312d663831313836613130393431"
        "1a0a566f69636547656e6965220b5461736b537461727465642880dac40932024f4b48005a35"
        "3032313739373933303437353531386664626464633037303030353035343430303030303030"
        "303030303030303430646536326264";
    uint8_t raw[512];
    size_t raw_len = from_hex(task_started_hex, raw, sizeof(raw));
    vg_wire_message_t msg;
    check(vg_wire_decode_response(raw, raw_len, &msg) == 0, "decode TaskStarted response");
    check(strcmp(msg.event, "TaskStarted") == 0, "TaskStarted event");
    check(strcmp(msg.task_id, task) == 0, "TaskStarted task_id");
    check(msg.status_code == 20000000, "TaskStarted status_code");
    check(strcmp(msg.status_text, "OK") == 0, "TaskStarted status_text");

    const char *asr_ended_hex =
        "0a2437393031383035612d633534392d346335382d383332642d353531343462623931386166"
        "122439393432336365372d306436392d343563662d623233322d373034363964376533666236"
        "1a0a566f69636547656e69652208415352456e6465642880dac40932024f4b3a467b226e6f5f"
        "636f6e74656e74223a747275652c227461736b5f726571756573745f7365715f6964223a302c"
        "227461736b5f726571756573745f74696d657374616d70223a307d48055a3530323137393739"
        "3330343735353138666462646463303730303035303534343030303030303030303030303030"
        "3430646536326264";
    raw_len = from_hex(asr_ended_hex, raw, sizeof(raw));
    check(vg_wire_decode_response(raw, raw_len, &msg) == 0, "decode ASREnded response");
    check(strcmp(msg.event, "ASREnded") == 0 && msg.has_seq_id && msg.seq_id == 5,
          "ASREnded event and seq_id");
    check(msg.payload && msg.payload_len > 20 &&
              memcmp(msg.payload, "{\"no_content\":true", 18) == 0,
          "ASREnded JSON payload exposed without copying");

    size_t cut = raw_len - 7;
    check(vg_wire_decode_response(raw, cut, &msg) == 0 && msg.truncated &&
              strcmp(msg.event, "ASREnded") == 0,
          "truncated frame retains already-decoded leading fields");
    raw[0] = 0x0f;
    check(vg_wire_decode_response(raw, 1, &msg) == -1, "invalid protobuf key rejected");

    if (failures) {
        fprintf(stderr, "%d wire test(s) failed\n", failures);
        return 1;
    }
    printf("all voicegenie wire tests passed\n");
    return 0;
}
