/*****************************************************
 * ESP-01 RS485-to-MQTT 桥接模块
 * 将RS485总线上的0xBB协议帧桥接到MQTT云平台
 *
 * 引脚: TX(GPIO1)→MAX485 DI, RX(GPIO3)←MAX485 RO
 *       IO0(GPIO0)→MAX485 DE+RE, IO2(GPIO2)→板载LED
 *
 * 开发板: NodeMCU 1.0 (ESP-12E Module)
 *****************************************************/

// 禁用 WiFiManager 调试输出（避免重启时串口打印 *wm: 日志）
#define WM_NODEBUG

#include <ESP8266WiFi.h>
#include <WiFiManager.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include "config.h"

// ============================================================
//  常量
// ============================================================
#define FRAME_HEADER_0      0xBB
#define FRAME_HEADER_1      0xBB
#define FRAME_MIN_LEN       28

// EEPROM地址映射
#define EEPROM_SIZE         512
#define EEPROM_MAGIC_ADDR   0       // 2字节: 0xAA55
#define EEPROM_MQTT_SERVER  4       // 40字节
#define EEPROM_MQTT_PORT    44      // 2字节
#define EEPROM_MQTT_USER    46      // 32字节
#define EEPROM_MQTT_PASS    78      // 32字节
#define EEPROM_MQTT_CLIENT  110     // 40字节

// ============================================================
//  MQTT Topic 缓冲区
// ============================================================
char MQTT_CLIENT_ID[32];
char TOPIC_UP[64];
char TOPIC_DOWN[64];
char TOPIC_STATUS[64];

// ============================================================
//  全局变量
// ============================================================
WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

char mqtt_server[40]   = MQTT_SERVER;
uint16_t mqtt_port     = MQTT_PORT;
char mqtt_user[32]     = MQTT_USER;
char mqtt_pass[32]     = MQTT_PASS;

uint8_t rxBuffer[MAX_FRAME_LEN];
uint16_t rxIndex = 0;
bool frameReceiving = false;
uint16_t expectedFrameLen = 0;

unsigned long lastHeartbeatTime = 0;
unsigned long lastBlinkTime = 0;

enum LedPattern {
    LED_OFF,
    LED_BLINK_FAST,
    LED_BLINK_SLOW,
    LED_FLASH
};
LedPattern currentLedPattern = LED_BLINK_FAST;

// ============================================================
//  WiFiManager 自定义参数
// ============================================================
WiFiManagerParameter custom_mqtt_server("mqtt_server", "MQTT Server", mqtt_server, 40);
WiFiManagerParameter custom_mqtt_port("mqtt_port", "MQTT Port", "1883", 6);
WiFiManagerParameter custom_mqtt_user("mqtt_user", "MQTT User (optional)", "", 32);
WiFiManagerParameter custom_mqtt_pass("mqtt_pass", "MQTT Password (optional)", "", 32);

// ============================================================
//  调试宏
// ============================================================
#ifdef DEBUG_SERIAL1_ENABLE
  #define DEBUG_INIT()     Serial1.begin(115200)
  #define DEBUG_PRINT(x)   Serial1.print(x)
  #define DEBUG_PRINTLN(x) Serial1.println(x)
#else
  #define DEBUG_INIT()
  #define DEBUG_PRINT(x)
  #define DEBUG_PRINTLN(x)
#endif

// ============================================================
//  LED 控制 (IO2, 低电平亮)
// ============================================================
void ledSet(bool on) {
    digitalWrite(PIN_LED, on ? LOW : HIGH);
}

void ledUpdate() {
    unsigned long now = millis();
    switch (currentLedPattern) {
        case LED_OFF:
            ledSet(false);
            break;
        case LED_BLINK_FAST:
            if (now - lastBlinkTime > 200) {
                lastBlinkTime = now;
                ledSet((now / 200) % 2 == 0);
            }
            break;
        case LED_BLINK_SLOW:
            if (now - lastBlinkTime > 500) {
                lastBlinkTime = now;
                ledSet((now / 500) % 2 == 0);
            }
            break;
        case LED_FLASH:
            ledSet(true);
            if (now - lastBlinkTime > 50) {
                lastBlinkTime = now;
                currentLedPattern = LED_OFF;
            }
            break;
    }
}

void ledIndicateActivity() {
    currentLedPattern = LED_FLASH;
    lastBlinkTime = millis();
}

// ============================================================
//  EEPROM 读写
// ============================================================
void loadConfig() {
    EEPROM.begin(EEPROM_SIZE);
    uint16_t magic = EEPROM.read(EEPROM_MAGIC_ADDR) |
                    (EEPROM.read(EEPROM_MAGIC_ADDR + 1) << 8);

    if (magic == 0xAA55) {
        for (int i = 0; i < 40; i++)
            mqtt_server[i] = EEPROM.read(EEPROM_MQTT_SERVER + i);
        mqtt_server[39] = '\0';

        mqtt_port = EEPROM.read(EEPROM_MQTT_PORT) |
                   (EEPROM.read(EEPROM_MQTT_PORT + 1) << 8);

        for (int i = 0; i < 32; i++)
            mqtt_user[i] = EEPROM.read(EEPROM_MQTT_USER + i);
        mqtt_user[31] = '\0';

        for (int i = 0; i < 32; i++)
            mqtt_pass[i] = EEPROM.read(EEPROM_MQTT_PASS + i);
        mqtt_pass[31] = '\0';

        DEBUG_PRINTLN("[EEPROM] Config loaded");
    } else {
        DEBUG_PRINTLN("[EEPROM] No valid config, using defaults");
    }
    EEPROM.end();
}

void saveConfig() {
    EEPROM.begin(EEPROM_SIZE);

    EEPROM.write(EEPROM_MAGIC_ADDR,     0xAA);
    EEPROM.write(EEPROM_MAGIC_ADDR + 1, 0x55);

    for (int i = 0; i < 40; i++)
        EEPROM.write(EEPROM_MQTT_SERVER + i, mqtt_server[i]);

    EEPROM.write(EEPROM_MQTT_PORT,      mqtt_port & 0xFF);
    EEPROM.write(EEPROM_MQTT_PORT + 1,  (mqtt_port >> 8) & 0xFF);

    for (int i = 0; i < 32; i++)
        EEPROM.write(EEPROM_MQTT_USER + i, mqtt_user[i]);
    for (int i = 0; i < 32; i++)
        EEPROM.write(EEPROM_MQTT_PASS + i, mqtt_pass[i]);

    EEPROM.commit();
    EEPROM.end();
    DEBUG_PRINTLN("[EEPROM] Config saved");
}

// ============================================================
//  WiFiManager 保存回调
// ============================================================
void saveConfigCallback() {
    DEBUG_PRINTLN("[WiFiManager] Saving MQTT settings...");

    strncpy(mqtt_server, custom_mqtt_server.getValue(), 40);
    mqtt_server[39] = '\0';

    long port = atol(custom_mqtt_port.getValue());
    if (port > 0 && port < 65536) mqtt_port = (uint16_t)port;

    strncpy(mqtt_user, custom_mqtt_user.getValue(), 32);
    mqtt_user[31] = '\0';

    strncpy(mqtt_pass, custom_mqtt_pass.getValue(), 32);
    mqtt_pass[31] = '\0';

    saveConfig();
}

// ============================================================
//  WiFi 配置
// ============================================================
void setupWiFiConfig() {
    WiFiManager wm;

    wm.addParameter(&custom_mqtt_server);
    wm.addParameter(&custom_mqtt_port);
    wm.addParameter(&custom_mqtt_user);
    wm.addParameter(&custom_mqtt_pass);

    wm.setSaveParamsCallback(saveConfigCallback);
    wm.setConfigPortalTimeout(AP_TIMEOUT);
    wm.setConnectTimeout(10);
    wm.setTitle("RS485 Bridge Config");
    wm.setShowInfoUpdate(false);
    wm.setShowInfoErase(false);
    wm.setShowDnsFields(true);
    wm.setHostname("GD32-RS485-Bridge");

    custom_mqtt_server.setValue(mqtt_server, 40);
    char portStr[8];
    sprintf(portStr, "%d", mqtt_port);
    custom_mqtt_port.setValue(portStr, 6);
    custom_mqtt_user.setValue(mqtt_user, 32);
    custom_mqtt_pass.setValue(mqtt_pass, 32);

    DEBUG_PRINTLN("[WiFiManager] Auto-connecting...");
    currentLedPattern = LED_BLINK_FAST;

    if (!wm.autoConnect(AP_NAME)) {
        DEBUG_PRINTLN("[WiFiManager] Failed! Rebooting...");
        delay(3000);
        ESP.restart();
    }

    DEBUG_PRINT("WiFi OK! IP: ");
    DEBUG_PRINTLN(WiFi.localIP());
}

// ============================================================
//  发送帧到RS485总线
// ============================================================
void sendFrameToRS485(const uint8_t* data, uint16_t len) {
    if (len == 0 || len > MAX_FRAME_LEN) return;

    DEBUG_PRINT("[TX] Sending ");
    DEBUG_PRINT(len);
    DEBUG_PRINT(" bytes: ");
    for (uint16_t i = 0; i < len; i++) {
        if (data[i] < 0x10) DEBUG_PRINT("0");
        DEBUG_PRINT(data[i]);
        DEBUG_PRINT(" ");
    }
    DEBUG_PRINTLN("");

    for (uint16_t i = 0; i < len; i++) {
        Serial.write(data[i]);
    }
    Serial.flush();
}

// ============================================================
//  Hex 工具函数
// ============================================================
void bytesToHexString(const uint8_t* data, uint16_t len, char* outHex) {
    const char hex[] = "0123456789ABCDEF";
    for (uint16_t i = 0; i < len; i++) {
        outHex[i * 2]     = hex[(data[i] >> 4) & 0x0F];
        outHex[i * 2 + 1] = hex[data[i] & 0x0F];
    }
    outHex[len * 2] = '\0';
}

uint8_t hexCharToNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0;
}

uint16_t hexStringToBytes(const char* hexStr, unsigned int hexLen,
                          uint8_t* outBuf, uint16_t outMax) {
    if (hexLen % 2 != 0 || hexLen == 0) return 0;
    uint16_t byteLen = hexLen / 2;
    if (byteLen > outMax) return 0;
    for (uint16_t i = 0; i < byteLen; i++) {
        outBuf[i] = (hexCharToNibble(hexStr[i * 2]) << 4)
                  | hexCharToNibble(hexStr[i * 2 + 1]);
    }
    return byteLen;
}

static char globalHexStr[MAX_FRAME_LEN * 2 + 1];

// ============================================================
//  接收并解析RS485数据帧
// ============================================================
void processRS485Data() {
    static unsigned long lastRxTime = 0;
    unsigned long now = millis();
    bool frameComplete = false;

    while (Serial.available()) {
        uint8_t byte = Serial.read();

        if (!frameReceiving) {
            // 帧头匹配: 先检查第二个0xBB（如果已匹配第一个），再检查第一个0xBB
            if (rxIndex == 1 && byte == FRAME_HEADER_1) {
                rxBuffer[1] = byte;
                rxIndex = 2;
                frameReceiving = true;
            } else if (byte == FRAME_HEADER_0) {
                rxBuffer[0] = byte;
                rxIndex = 1;
                lastRxTime = now;
            } else {
                rxIndex = 0;
            }
        } else {
            if (rxIndex < MAX_FRAME_LEN) {
                rxBuffer[rxIndex++] = byte;
            } else {
                frameReceiving = false;
                rxIndex = 0;
                continue;
            }

            // 第3个字节为长度字段，计算预期帧长
            if (rxIndex == 3) {
                expectedFrameLen = (uint16_t)byte + 2;
                if (expectedFrameLen < 4 || expectedFrameLen > MAX_FRAME_LEN) {
                    frameReceiving = false;
                    rxIndex = 0;
                    continue;
                }
            }

            // 收满一帧
            if (rxIndex >= expectedFrameLen && expectedFrameLen > 0) {
                frameComplete = true;
                break;
            }
        }

        lastRxTime = now;
    }

    // 超时保护: 10ms无新数据且已收至少4字节则强制完成
    if (!frameComplete && frameReceiving && rxIndex >= 4 && (now - lastRxTime > 10)) {
        frameComplete = true;
    }

    if (frameComplete) {
        ESP.wdtFeed();
        publishFrameToMQTT(rxBuffer, rxIndex);
        ledIndicateActivity();

        frameReceiving = false;
        rxIndex = 0;
        expectedFrameLen = 0;
    }
}

// ============================================================
//  发布帧到MQTT
// ============================================================
void publishFrameToMQTT(const uint8_t* data, uint16_t len) {
    if (!mqttClient.connected()) return;

    // 命令黑名单过滤
    if (len > 25) {
        uint8_t cmd = data[25];
        switch (cmd) {
            case 0x00: case 0x10: case 0x20: case 0x30:
            case 0x71: case 0xCC: case 0xDD: case 0xEE:
                DEBUG_PRINTLN("[BLOCKED]");
                return;
        }
    }

    bytesToHexString(data, len, globalHexStr);
    bool success = mqttClient.publish(TOPIC_UP, globalHexStr);

    if (success) {
        DEBUG_PRINT("[SENT OK] Len=");
        DEBUG_PRINTLN(len);
    } else {
        DEBUG_PRINTLN("[SEND FAIL]");
    }
}

// ============================================================
//  MQTT 回调 (接收云平台下发指令)
// ============================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
    DEBUG_PRINT("[MQTT] len=");
    DEBUG_PRINTLN(length);

    uint8_t frameData[MAX_FRAME_LEN];
    uint16_t frameLen = 0;

    // 判断是否为Hex字符串
    bool isHex = (length >= 4);
    if (isHex) {
        for (unsigned int i = 0; i < length; i++) {
            char c = (char)payload[i];
            if (!isxdigit(c)) { isHex = false; break; }
        }
    }

    if (isHex) {
        frameLen = hexStringToBytes((const char*)payload, length, frameData, MAX_FRAME_LEN);
    } else {
        if (length > MAX_FRAME_LEN) return;
        memcpy(frameData, payload, length);
        frameLen = length;
    }

    // 帧头校验
    if (frameLen < 4 || frameData[0] != FRAME_HEADER_0 || frameData[1] != FRAME_HEADER_1) {
        DEBUG_PRINTLN("[ERROR] Invalid frame header");
        return;
    }

    // 长度校验
    uint16_t declaredLen = (uint16_t)frameData[2] + 2;
    if (frameLen < declaredLen) {
        DEBUG_PRINTLN("[ERROR] Len mismatch");
        return;
    }

    DEBUG_PRINT("[DOWN] Forward, len=");
    DEBUG_PRINTLN(frameLen);

    ledIndicateActivity();
    sendFrameToRS485(frameData, frameLen);
}

// ============================================================
//  MQTT 连接
// ============================================================
void setupMQTT() {
    mqttClient.setServer(mqtt_server, mqtt_port);
    mqttClient.setCallback(mqttCallback);
    mqttClient.setBufferSize(512);
    mqttClient.setKeepAlive(60);
}

bool connectMQTT() {
    DEBUG_PRINT("Connect MQTT: ");
    DEBUG_PRINT(mqtt_server);
    DEBUG_PRINT(":");
    DEBUG_PRINTLN(mqtt_port);

    String willTopic = String(TOPIC_STATUS);
    String willPayload = "{\"status\":\"offline\"}";

    if (mqttClient.connect(MQTT_CLIENT_ID, mqtt_user, mqtt_pass,
                           willTopic.c_str(), 0, true, willPayload.c_str())) {
        DEBUG_PRINTLN("MQTT OK!");
        mqttClient.subscribe(TOPIC_DOWN);
        DEBUG_PRINT("Sub: ");
        DEBUG_PRINTLN(TOPIC_DOWN);

        StaticJsonDocument<128> doc;
        doc["status"] = "online";
        doc["ip"] = WiFi.localIP().toString();
        String json;
        serializeJson(doc, json);
        mqttClient.publish(TOPIC_STATUS, json.c_str(), true);

        currentLedPattern = LED_OFF;
        return true;
    } else {
        DEBUG_PRINT("MQTT FAIL! rc=");
        DEBUG_PRINTLN(mqttClient.state());
        return false;
    }
}

// ============================================================
//  心跳上报
// ============================================================
void sendHeartbeat() {
    if (!mqttClient.connected()) return;
    StaticJsonDocument<256> doc;
    doc["status"]    = "online";
    doc["ip"]        = WiFi.localIP().toString();
    doc["rssi"]      = WiFi.RSSI();
    doc["uptime_s"]  = millis() / 1000;
    doc["free_heap"] = ESP.getFreeHeap();
    String json;
    serializeJson(doc, json);
    mqttClient.publish(TOPIC_STATUS, json.c_str());
    DEBUG_PRINT("[STATUS] ");
    DEBUG_PRINTLN(json);
}

// ============================================================
//  断线重连
// ============================================================
void checkReconnect() {
    static unsigned long lastReconnectTime = 0;
    unsigned long now = millis();
    if (now - lastReconnectTime < 5000) return;
    lastReconnectTime = now;

    if (WiFi.status() != WL_CONNECTED) {
        DEBUG_PRINTLN("[RECON] WiFi lost");
        WiFi.reconnect();
        currentLedPattern = LED_BLINK_SLOW;
        return;
    }

    if (!mqttClient.connected()) {
        DEBUG_PRINTLN("[RECON] MQTT lost");
        if (connectMQTT()) {
            currentLedPattern = LED_OFF;
        } else {
            currentLedPattern = LED_BLINK_SLOW;
        }
    }
}

// ============================================================
//  setup()
// ============================================================
void setup() {
    uint8_t mac[6];
    WiFi.macAddress(mac);

    sprintf(MQTT_CLIENT_ID, "MJ_GATEWAY_8266_%02X%02X%02X%02X%02X%02X",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    DEBUG_PRINT("[INFO] Client ID: ");
    DEBUG_PRINTLN(MQTT_CLIENT_ID);

    char macStr[13];
    sprintf(macStr, "%02X%02X%02X%02X%02X%02X",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    const char* basePrefix = "sys/iot/ESP8266/";
    sprintf(TOPIC_UP, "%s%s/up", basePrefix, macStr);
    sprintf(TOPIC_DOWN, "%s%s/down", basePrefix, macStr);
    sprintf(TOPIC_STATUS, "%s%s/status", basePrefix, macStr);

    DEBUG_PRINT("[INFO] Topic UP: ");
    DEBUG_PRINTLN(TOPIC_UP);
    DEBUG_PRINT("[INFO] Topic DOWN: ");
    DEBUG_PRINTLN(TOPIC_DOWN);

    pinMode(PIN_LED, OUTPUT);
    ledSet(false);

    Serial.begin(RS485_BAUD);
    DEBUG_INIT();
    delay(300);

    DEBUG_PRINTLN();
    DEBUG_PRINTLN("================================");
    DEBUG_PRINTLN(" ESP-01 RS485 Bridge v2.0");
    DEBUG_PRINTLN("================================");

    loadConfig();
    setupWiFiConfig();
    setupMQTT();

    if (connectMQTT()) {
        currentLedPattern = LED_OFF;
    } else {
        currentLedPattern = LED_BLINK_SLOW;
    }

    DEBUG_PRINTLN("================================");
    DEBUG_PRINTLN(" Ready! Monitoring RS485 bus...");
    DEBUG_PRINTLN("================================");
}

// ============================================================
//  loop()
// ============================================================
void loop() {
    ledUpdate();

    if (WiFi.status() != WL_CONNECTED || !mqttClient.connected()) {
        checkReconnect();
    }

    if (mqttClient.connected()) {
        mqttClient.loop();
    }

    processRS485Data();

    unsigned long now = millis();
    if (now - lastHeartbeatTime > HEARTBEAT_INTERVAL) {
        lastHeartbeatTime = now;
        sendHeartbeat();
    }

    ESP.wdtFeed();
}
