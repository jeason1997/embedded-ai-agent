#pragma once
#include <stdbool.h>
#include "cJSON.h"

/* send takes ownership of the object. History never emits turn state or PCM. */
void history_command(int fd, const cJSON *request, bool (*send)(int, cJSON *));
