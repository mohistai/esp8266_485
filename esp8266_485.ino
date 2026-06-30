/*****************************************************
 * ESP-01 RS485-to-MQTT 桥接模块
 * 将RS485总线上的0xBB协议帧桥接到MQTT云平台
 *
 * 引脚: TX(GPIO1)→MAX485 DI, RX(GPIO3)←MAX485 RO
 *       IO2(GPIO2)→板载LED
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

// 带空格分隔的Hex字符串转字节 (如 "04 D5 CF CD 32 28 D2 FB" → 8字节)
uint16_t hexSpacedToBytes(const char* hexStr, uint8_t* outBuf, uint16_t outMax) {
    uint16_t byteLen = 0;
    const char* p = hexStr;
    while (*p && byteLen < outMax) {
        // 跳过空格
        while (*p == ' ') p++;
        if (!*p) break;
        if (!isxdigit(p[0]) || !isxdigit(p[1])) return 0;
        outBuf[byteLen++] = (hexCharToNibble(p[0]) << 4) | hexCharToNibble(p[1]);
        p += 2;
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

            // 第3个字节为长度低字节，第4个字节高4bit=0xF预留，低4bit=偏移量
            // 数据长度 = byte[2] + 偏移量*256，帧总长 = 数据长度 + 2(帧头)
            if (rxIndex == 4) {
                uint16_t dataLen = (uint16_t)rxBuffer[2] | (((uint16_t)rxBuffer[3] & 0x0F) << 8);
                expectedFrameLen = dataLen + 2;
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
//  JSON 转换: 二进制帧 → JSON (上报用)
//  帧格式: BB BB len offset seq mode[2] src[8] dst[8] enc dataCode data... crc[2]
//  输出JSON: {"target":"..","source":"..","mode":"..","num":"..","control":XX,"func":[...],"crc":".."}
// ============================================================
#ifdef PROTOCOL_JSON

// 将字节数组格式化为带空格的Hex字符串 (如 "04 D5 CF CD 32 28 D2 FB")
void bytesToHexSpaced(const uint8_t* data, uint16_t len, char* out, uint16_t outMax) {
    uint16_t pos = 0;
    for (uint16_t i = 0; i < len && pos + 3 <= outMax; i++) {
        if (i > 0) out[pos++] = ' ';
        out[pos++] = "0123456789ABCDEF"[data[i] >> 4];
        out[pos++] = "0123456789ABCDEF"[data[i] & 0x0F];
    }
    out[pos] = '\0';
}

void frameToJson(const uint8_t* data, uint16_t len, char* jsonOut, uint16_t jsonMax) {
    if (len < 28) {
        snprintf(jsonOut, jsonMax, "{}");
        return;
    }

    uint16_t dataCode = data[25];

    // 各字段 → 带空格Hex字符串
    char targetStr[24];  bytesToHexSpaced(data + 16, 8, targetStr, sizeof(targetStr));
    char sourceStr[24];  bytesToHexSpaced(data + 8,  8, sourceStr, sizeof(sourceStr));
    char modeStr[6];     bytesToHexSpaced(data + 6,  2, modeStr,   sizeof(modeStr));
    char numStr[6];      bytesToHexSpaced(data + 4,  2, numStr,    sizeof(numStr));
    char crcStr[6];      bytesToHexSpaced(data + len - 2, 2, crcStr, sizeof(crcStr));

    // 构建 func 数组
    // 数据区: funcCount | funcId | dataType | chCount | ch1_id | ch1_val | ch2_id | ch2_val | ...
    // 每个通道占用2字节: 通道号 + 通道值
    String funcJson = "[";
    uint16_t pos = 26;

    if (pos >= len - 2) {
        funcJson += "]";
    } else {
        uint8_t funcCount = data[pos++];  // 功能数量

        for (uint8_t fc = 0; fc < funcCount && pos + 3 <= len - 2; fc++) {
            uint8_t funcId   = data[pos++];
            uint8_t dataType = data[pos++];
            uint8_t chCount  = data[pos++];

            if (pos + chCount * 2 > len - 2) break;

            if (fc > 0) funcJson += ",";
            funcJson += "{\"funcId\":";
            funcJson += funcId;
            funcJson += ",\"dataType\":";
            funcJson += dataType;
            funcJson += ",\"value\":[";

            for (uint8_t c = 0; c < chCount; c++) {
                if (c > 0) funcJson += ",";
                uint8_t chId = data[pos++];
                uint8_t chVal = data[pos++];
                char chKey[3];
                sprintf(chKey, "%02X", chId);
                funcJson += "{\"ch\":\"";
                funcJson += chKey;
                funcJson += "\",\"val\":";
                funcJson += chVal;
                funcJson += "}";
            }
            funcJson += "]}";  // 关 value 数组 和 func 对象
        }
        funcJson += "]";
    }

    snprintf(jsonOut, jsonMax,
        "{\"target\":\"%s\","
        "\"source\":\"%s\","
        "\"mode\":\"%s\","
        "\"num\":\"%s\","
        "\"control\":%d,"
        "\"func\":%s,"
        "\"crc\":\"%s\"}",
        targetStr, sourceStr, modeStr, numStr,
        dataCode, funcJson.c_str(), crcStr);
}
#endif

// ============================================================
//  JSON 转换: JSON → 二进制帧 (下发用)
//  输入JSON: {"target":"..","source":"..","mode":"..","num":"..","control":XX,"func":[...],"crc":".."}
//  输出帧:   BB BB len offset seq mode[2] src[8] dst[8] 0x00 dataCode data... crc[2]
// ============================================================
#ifdef PROTOCOL_JSON
uint16_t jsonToFrame(const char* json, uint8_t* frameOut, uint16_t frameMax) {
    StaticJsonDocument<1024> doc;
    DeserializationError err = deserializeJson(doc, json);
    if (err) return 0;

    const char* target = doc["target"] | "";
    const char* source = doc["source"] | "";
    const char* mode   = doc["mode"]   | "";
    const char* num    = doc["num"]    | "";
    int control = doc["control"] | -1;
    const char* crc    = doc["crc"]    | "";

    // target/source: 8字节带空格 = 23字符 ("00 00 00 00 00 00 00 02")
    // mode/num/crc: 2字节带空格 = 5字符 ("9A 08" / "00 0A" / "4E FC")
    if (strlen(target) < 23 || strlen(source) < 23 || strlen(mode) < 5 || strlen(num) < 5 || control < 0 || strlen(crc) < 5)
        return 0;

    uint16_t pos = 0;

    // 帧头
    frameOut[pos++] = 0xBB;
    frameOut[pos++] = 0xBB;

    // 长度占位 (后面回填)
    uint16_t lenPos = pos;
    pos += 2;

    // 序列号 (2字节) - "00 0A" → 0x00,0x0A
    uint8_t numBuf[2];
    if (hexSpacedToBytes(num, numBuf, 2) != 2) return 0;
    frameOut[pos++] = numBuf[0];
    frameOut[pos++] = numBuf[1];

    // 模块型号+版本 (2字节) - "9A 08" → 0x9A,0x08
    uint8_t modeBuf[2];
    if (hexSpacedToBytes(mode, modeBuf, 2) != 2) return 0;
    frameOut[pos++] = modeBuf[0];
    frameOut[pos++] = modeBuf[1];

    // 源地址 (8字节) - "04 D5 CF CD 32 28 D2 FB" → 8字节
    uint8_t srcBuf[8];
    if (hexSpacedToBytes(source, srcBuf, 8) != 8) return 0;
    memcpy(frameOut + pos, srcBuf, 8); pos += 8;

    // 目标地址 (8字节) - "00 00 00 00 00 00 00 02" → 8字节
    uint8_t dstBuf[8];
    if (hexSpacedToBytes(target, dstBuf, 8) != 8) return 0;
    memcpy(frameOut + pos, dstBuf, 8); pos += 8;

    // 加密类型 (固定0)
    frameOut[pos++] = 0x00;

    // 数据码
    frameOut[pos++] = (uint8_t)control;

    // func 数据区: funcCount | funcId | dataType | chCount | ch1_id | ch1_val | ...
    // 每个通道占用2字节: 通道号 + 通道值
    uint8_t funcCountPos = pos++;  // 功能数量占位，后面回填
    uint8_t funcCount = 0;

    JsonArray func = doc["func"].as<JsonArray>();
    for (JsonObject f : func) {
        int funcId   = f["funcId"]   | 0;
        int dataType = f["dataType"] | 1;
        frameOut[pos++] = (uint8_t)funcId;
        frameOut[pos++] = (uint8_t)dataType;

        // 通道数量占位，后面回填
        uint8_t chCountPos = pos++;
        uint8_t chCount = 0;

        JsonArray val = f["value"].as<JsonArray>();
        for (JsonObject ch : val) {
            const char* chStr = ch["ch"] | "00";
            uint8_t chId = (uint8_t)strtoul(chStr, NULL, 16);
            int chVal = ch["val"] | 0;
            frameOut[pos++] = chId;                     // 通道号
            frameOut[pos++] = (uint8_t)(chVal & 0xFF);  // 通道值
            chCount++;
        }
        frameOut[chCountPos] = chCount;
        funcCount++;
    }
    frameOut[funcCountPos] = funcCount;

    // CRC (2字节) - "4E FC" → 0x4E,0xFC
    uint8_t crcBuf[2];
    if (hexSpacedToBytes(crc, crcBuf, 2) != 2) return 0;
    frameOut[pos++] = crcBuf[0];
    frameOut[pos++] = crcBuf[1];

    // 回填长度: byte[2]=数据长度低字节, byte[3]高4bit=0xF预留, 低4bit=偏移量
    uint16_t dataLen = pos - 2;
    frameOut[lenPos] = (uint8_t)(dataLen & 0xFF);
    frameOut[lenPos + 1] = 0xF0 | (uint8_t)((dataLen >> 8) & 0x0F);

    return pos;
}
#endif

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

    bool success;
#ifdef PROTOCOL_JSON
    char jsonBuf[1024];
    frameToJson(data, len, jsonBuf, sizeof(jsonBuf));
    success = mqttClient.publish(TOPIC_UP, jsonBuf);
#else
    bytesToHexString(data, len, globalHexStr);
    success = mqttClient.publish(TOPIC_UP, globalHexStr);
#endif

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

#ifdef PROTOCOL_JSON
    // JSON模式: 将JSON转为二进制帧
    char jsonBuf[1024];
    if (length >= sizeof(jsonBuf)) length = sizeof(jsonBuf) - 1;
    memcpy(jsonBuf, payload, length);
    jsonBuf[length] = '\0';

    frameLen = jsonToFrame(jsonBuf, frameData, MAX_FRAME_LEN);
    if (frameLen == 0) {
        DEBUG_PRINTLN("[ERROR] JSON parse failed");
        return;
    }
#else
    // 透传模式: Hex字符串转二进制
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
#endif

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
