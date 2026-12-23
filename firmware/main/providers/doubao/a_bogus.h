#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *device_id;
    const char *web_id;
    const char *tea_uuid;
    const char *web_tab_id;
    const char *fp;
    const char *ms_token;
    const char *user_agent;
} doubao_params_t;

/* Build "/samantha/chat/completion?...&a_bogus=..." for the exact body_json bytes. */
int doubao_build_path(const doubao_params_t *p, const char *body_json, uint64_t now_ms,
                      char *out, size_t out_size);

/* Deterministic RNG source for host-side self tests (pass NULL to restore hardware RNG). */
void abogus_set_test_rand(const uint16_t *values, int count);

#ifdef __cplusplus
}
#endif
