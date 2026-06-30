# ESP8266 RS485-to-MQTT 协议转换网关

基于 ESP8266 的 RS485 到 MQTT 双向网关。将 RS485 总线上的二进制协议帧解析为 JSON 上报云端，并支持云平台通过 JSON 下发指令控制 RS485 设备。

## 功能特性

- **协议转换**：
  - **上行**：监听 RS485 数据，解析二进制帧，转换为 JSON 发布到 MQTT
  - **下行**：订阅 MQTT 主题，接收 JSON 指令，转换为二进制帧发送至 RS485
- **双模式切换**：支持「JSON 模式」和「透传模式」，通过 `config.h` 宏切换
- **智能配网**：集成 `WiFiManager`，首次使用或配网失败时自动开启 AP (`MJ_RS485_Config`)，提供 Web 页面配置
- **持久化存储**：使用 EEPROM 保存 MQTT 服务器、端口、用户名和密码
- **状态指示**：通过板载 LED (GPIO2) 显示 WiFi/MQTT 连接状态及数据活动
- **心跳保活**：每 30 秒上报设备状态（IP, RSSI, 内存, 运行时间）
- **数据过滤**：内置命令黑名单，过滤特定 RS485 指令（0x00, 0x10, 0x20, 0x30, 0x71, 0xCC, 0xDD, 0xEE）

## 硬件要求

- **主控模块**：ESP-01 / ESP-01S 或 NodeMCU (ESP-12E)
- **RS485 收发器**：MAX485 或 SP3485
- **电源**：3.3V 稳定电源

### 引脚连接

| ESP8266 | 功能 | MAX485 | 备注 |
|:---|:---|:---|:---|
| GPIO1 (TX) | UART TX | DI | 发送数据 |
| GPIO3 (RX) | UART RX | RO | 接收数据 |
| GPIO2 | LED | 板载 LED | 低电平点亮 |
| VCC | 3.3V | VCC | |
| GND | GND | GND | 共地 |

## 软件配置

### 依赖库

在 Arduino IDE 库管理器中安装：

- `ESP8266WiFi`（内置）
- `WiFiManager` by tzapu
- `PubSubClient` by Nick O'Leary
- `ArduinoJson` by Benoit Blanchon（v6）
- `EEPROM`（内置）

### 配置文件 (`config.h`)

```cpp
// WiFi 默认配置
#define WIFI_SSID       "your_wifi_ssid"
#define WIFI_PASSWORD   "your_wifi_password"

// MQTT 默认配置
#define MQTT_SERVER     "mqtt.yourserver.com"
#define MQTT_PORT       1883
#define MQTT_USER       "username"
#define MQTT_PASS       "password"

// RS485 波特率
#define RS485_BAUD      115200

// 协议模式（二选一）
#define PROTOCOL_JSON           // JSON 模式（推荐）
//#define PROTOCOL_PASSTHROUGH  // 透传模式

// 调试开关
//#define DEBUG_SERIAL1_ENABLE
```

## 通信协议

### 二进制帧格式

| 偏移 | 长度 | 字段 | 说明 |
|:---|:---|------|------|
| 0 | 2 | 帧头 | 固定 `BB BB` |
| 2 | 1 | 数据长度低字节 | 数据区长度（含长度字段自身） |
| 3 | 1 | 预留+偏移 | 高 4bit 固定 `F`，低 4bit 为长度偏移量 |
| 4 | 2 | 序列号 | 每帧递增 |
| 6 | 1 | 模块型号 | |
| 7 | 1 | 模块版本 | |
| 8 | 8 | 源地址 | 发送方唯一标识 |
| 16 | 8 | 目标地址 | 接收方唯一标识 |
| 24 | 1 | 加密类型 | 固定 0x00 |
| 25 | 1 | 数据码 | 控制码/状态码 |
| 26 | 1 | 功能数量 | 本帧包含的功能个数 |
| 27+ | N | 功能数据 | 见下方功能数据格式 |
| 末尾-2 | 2 | CRC | CRC-16/MODBUS |

- **帧总长** = 数据长度 + 2（帧头）
- **数据长度** = `byte[2] + (byte[3] & 0x0F) × 256`
- 最小帧长：28 字节，最大帧长：256 字节

### 功能数据格式

```
funcCount | funcId | dataType | chCount | ch1_id | ch1_val | ch2_id | ch2_val | ...
```

每个功能块：
- `funcId`（1 字节）：功能 ID
- `dataType`（1 字节）：数据类型
- `chCount`（1 字节）：通道数量
- 每个通道 2 字节：`通道号 + 通道值`

### MQTT JSON 格式

**上行（up）/ 下行（down）：**

```json
{
  "target": "00 00 00 00 00 00 00 02",
  "source": "04 D5 CF CD 32 28 D2 FB",
  "mode": "9A 08",
  "num": "00 0A",
  "control": 33,
  "func": [
    {
      "funcId": 1,
      "dataType": 1,
      "value": [
        {"ch": "01", "val": 1},
        {"ch": "02", "val": 1},
        {"ch": "03", "val": 1}
      ]
    }
  ],
  "crc": "F8 B2"
}
```

**状态上报（status）：**

```json
{
  "status": "online",
  "ip": "192.168.1.100",
  "rssi": -65,
  "uptime_s": 12345,
  "free_heap": 24000
}
```

### MQTT Topic

| Topic | 方向 | 用途 |
|------|:---:|------|
| `sys/iot/ESP8266/{MAC}/up` | 设备 → 云 | 数据上报 |
| `sys/iot/ESP8266/{MAC}/down` | 云 → 设备 | 下发指令 |
| `sys/iot/ESP8266/{MAC}/status` | 设备 → 云 | 状态心跳 |

## 使用说明

### 首次使用

1. 烧录固件到 ESP8266
2. 上电后 LED 快速闪烁，设备开启热点 `MJ_RS485_Config`
3. 手机连接该热点，访问 `192.168.4.1`
4. 配置 WiFi 和 MQTT 参数，保存后自动重启
5. LED 熄灭表示连接成功

### 指示灯

| 状态 | 含义 |
|------|------|
| 快闪（200ms） | 配网模式 / 连接 WiFi |
| 慢闪（500ms） | WiFi 已连，MQTT 断连 |
| 熄灭 | 全部正常 |
| 短闪 | 数据收发 |

## 故障排除

### RS485 通信失败
- 检查波特率（默认 115200）
- 检查 A/B 线是否接反

### MQTT 连接失败
- 检查服务器地址、端口、用户名和密码
- 检查防火墙
- 查看 status 消息确认状态

## 版本历史

- **v2.1**：修复帧长度解析（byte[2] + offset×256）；修正通道格式为通道号+通道值各 1 字节；value 改为有序 JSON 数组；优化下行帧长度回填
- **v2.0**：增加 JSON 协议模式，支持协议转换；优化帧解析与超时保护；增加命令黑名单
- **v1.0**：透传模式，Hex 字符串收发

## 许可证

本项目仅供学习和参考使用。
