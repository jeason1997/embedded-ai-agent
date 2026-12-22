// ESP32 -> 豆包网关（在 PC / Linux 小主机上运行：python doubao_cli.py serve）
// ESP32 不运行浏览器、不保存豆包 Cookie/API Key，只保存网关 Token。
// 依赖：ArduinoJson 7.x（库管理器安装）；Arduino-ESP32 core 2.x/3.x。
// 注意：示例为局域网 HTTP；跨公网请让网关走 HTTPS 反向代理并校验证书。

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

static const char* WIFI_SSID     = "WIFI_SSID";
static const char* WIFI_PASSWORD = "WIFI_PASSWORD";
static const char* GATEWAY_URL   = "http://GATEWAY_HOST:8765/chat"; // 网关局域网 IP/主机名
static const char* GATEWAY_TOKEN = "GATEWAY_TOKEN";                 // serve 启动时打印/配置的 Token
static const char* DEVICE_SESSION = "esp32-livingroom";             // 每个设备/对话用不同 session 名

static bool askDoubao(const String& text, bool deepThink, String& answer) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected");
    return false;
  }

  JsonDocument req;
  req["text"] = text;
  req["session"] = DEVICE_SESSION;
  req["deep_think"] = deepThink;
  String body;
  serializeJson(req, body);

  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(60000); // 毫秒；HTTPClient 的超时字段上限约 65s，长回答可改用流式/异步任务
  if (!http.begin(client, GATEWAY_URL)) {
    Serial.println("http.begin failed");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + GATEWAY_TOKEN);

  int code = http.POST(body);
  if (code <= 0) {
    Serial.printf("POST failed: %s\n", http.errorToString(code).c_str());
    http.end();
    return false;
  }
  String resp = http.getString();
  http.end();

  if (code != 200) {
    Serial.printf("HTTP %d: %s\n", code, resp.c_str());
    return false;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, resp);
  if (err) {
    Serial.printf("JSON error: %s\n", err.c_str());
    return false;
  }
  if (!(doc["ok"] | false)) {
    Serial.printf("gateway error: %s\n", (doc["error"] | ""));
    return false;
  }
  answer = doc["answer"] | "";
  return answer.length() > 0;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print('.');
  }
  Serial.printf("\nWiFi OK %s\n", WiFi.localIP().toString().c_str());

  String ans;
  if (askDoubao("用一句话介绍你自己", false, ans)) {
    Serial.println(ans);
  } else {
    Serial.println("(request failed)");
  }
}

void loop() {
  if (!Serial.available()) {
    delay(10);
    return;
  }
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (line.isEmpty()) return;

  String ans;
  if (askDoubao(line, false, ans)) {
    Serial.println(ans);
  } else {
    Serial.println("(request failed)");
  }
  delay(10);
}
