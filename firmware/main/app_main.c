#include <stdio.h>
#include "esp_log.h"
#include "sdkconfig.h"

#include "agent.h"
#include "device.h"
#include "frontends.h"
#include "runtime.h"
#ifdef AGENT_LUA
#include "scripts.h"
#endif

/* CMake binds adapters here. Other modules only depend on their interfaces. */
extern const agent_chat_t AGENT_CHAT_IMPL;
#ifdef AGENT_SPEECH_IMPL
extern const agent_speech_t AGENT_SPEECH_IMPL;
#endif

static const agent_t agent = {
    .chat = &AGENT_CHAT_IMPL,
#ifdef AGENT_LUA
    .exchange = script_exchange,
#endif
#ifdef AGENT_SPEECH_IMPL
    .speech = &AGENT_SPEECH_IMPL,
    .spool = &device_spool,
    .executor = &runtime_speech,
#endif
};

void app_main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);
    esp_log_level_set("*", ESP_LOG_WARN);
    printf("\nEmbedded AI Agent | %s | chat=%s | speech=%s\n",
           CONFIG_IDF_TARGET, agent.chat->name, agent.speech ? agent.speech->name : "none");
    char id[AGENT_ID_SIZE];
    if (!agent_has_chat(&agent)) puts("[config] 请检查对话服务的密钥和参数");
    if (agent.speech && !agent_has_speech(&agent)) puts("[config] 请检查语音服务的登录配置");
    device_start(agent.chat, id);
    ESP_ERROR_CHECK(runtime_start(&agent, id));
#ifdef AGENT_WEB
    esp_err_t web = web_start();
    if (web == ESP_OK) puts("[web] ws://<device-ip>:8080/ws");
    else printf("[web] startup failed: %s\n", esp_err_to_name(web));
#endif
    i2s_autostart();
    console_run();
}
