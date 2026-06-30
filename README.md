# ESP8266 RS485-to-MQTT Bridge

基于 ESP8266 的 RS485 到 MQTT 双向透明传输网关。将 RS485 总线上的自定义二进制协议帧转换为 MQTT 消息上报至云端，并支持通过 MQTT 下发指令控制 RS485 设备。

## 功能特性

- **双向透传**：
  - **上行**：监听 RS485 数据，解析以 `0xBB 0xBB` 开头的帧，转换为 Hex 字符串发布到 MQTT。
  - **下行**：订阅 MQTT 主题，接收 Hex 字符串或二进制数据，校验后发送至 RS485。
- **智能配网**：集成 `WiFiManager`，首次使用或配网失败时自动开启 AP (`MJ_RS485_Config`)，提供 Web 页面配置 WiFi 和 MQTT 参数。
- **持久化存储**：使用 EEPROM 保存 MQTT 服务器、端口、用户名和密码，断电不丢失。
- **状态指示**：通过板载 LED (GPIO2) 显示 WiFi/MQTT 连接状态及数据传输活动。
- **心跳保活**：定期上报设备状态（IP, RSSI, 内存, 运行时间）。
- **数据过滤**：内置命令黑名单机制，可过滤特定的 RS485 指令不上报。

## 硬件要求

- **主控模块**：ESP-01 / ESP-01S 或 NodeMCU (ESP-12E)
- **RS485 收发器**：MAX485 或 SP3485 模块
- **电源**：3.3V 稳定电源

### 引脚连接

| ESP8266 引脚 | 功能 | 连接 MAX485 | 备注 |
|:---|:---|:---|:---|
| **GPIO1 (TX)** | UART TX | **DI** | 发送数据 |
| **GPIO3 (RX)** | UART RX | **RO** | 接收数据 |
| **GPIO0** | DE/RE 控制 | **DE & RE** | 方向控制 |
| **GPIO2** | LED | 板载 LED | 低电平点亮 |
| **VCC** | 3.3V | VCC | 确保电流充足 |
| **GND** | GND | GND | 共地 |

## 软件配置

### 依赖库

请在 Arduino IDE 库管理器中安装以下库：

- `ESP8266WiFi` (内置)
- `WiFiManager` by tzapu
- `PubSubClient` by Nick O'Leary
- `ArduinoJson` by Benoit Blanchon (建议 v6)
- `EEPROM` (内置)

### 配置文件 (`config.h`)

主要默认参数在 `config.h` 中定义：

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

// 调试开关（取消注释以启用 Serial1 调试输出）
// #define DEBUG_SERIAL1_ENABLE
```

## 通信协议

### 帧格式

所有数据帧遵循以下结构：

| 字节索引 | 内容 | 说明 |
|:---:|------|------|
| 0 | `0xBB` | 帧头 1 |
| 1 | `0xBB` | 帧头 2 |
| 2 | `LEN` | 数据负载长度 (N) |
| 3 ~ N+2 | `DATA` | 数据负载 |
| ... | ... | (可选) 校验位，取决于具体业务协议 |

- 最小帧长：4 字节
- 最大帧长：256 字节

### MQTT Topic 规范

Topic 基于设备 MAC 地址动态生成，前缀为 `sys/iot/ESP8266/`。

**上行数据（RS485 → Cloud）：**
- Topic: `sys/iot/ESP8266/{MAC}/up`
- Payload: Hex 字符串（例如：`BBBB050102030405`）

**下行指令（Cloud → RS485）：**
- Topic: `sys/iot/ESP8266/{MAC}/down`
- Payload: Hex 字符串或原始二进制

**状态上报：**
- Topic: `sys/iot/ESP8266/{MAC}/status`
- Payload: JSON 格式

```json
{
  "status": "online",
  "ip": "192.168.1.100",
  "rssi": -65,
  "uptime_s": 12345,
  "free_heap": 24000
}
```

## 使用说明

### 首次使用

1. 烧录固件到 ESP8266。
2. 设备上电，LED 快速闪烁表示正在尝试连接 WiFi。
3. 如果连接失败，设备会开启名为 `MJ_RS485_Config` 的 WiFi 热点。
4. 手机或电脑连接该热点，浏览器会自动弹出配置页面（或访问 `192.168.4.1`）。
5. 输入 WiFi 账号密码以及 MQTT 服务器信息。
6. 保存并重启，设备将尝试连接新配置的网络。

### 指示灯状态

| 状态 | 含义 |
|------|------|
| 快闪 (200ms) | WiFi 配网模式 / 正在连接 WiFi |
| 慢闪 (500ms) | WiFi 已连接，MQTT 连接失败 / 正在重连 |
| 熄灭 | WiFi 和 MQTT 均连接正常，空闲状态 |
| 短促闪烁 | 检测到 RS485 数据收发活动 |

## 故障排除

### 无法看到日志

ESP-01 只有一个硬件串口 (Serial0)，且已用于 RS485 通信。若要调试，请暂时断开 RS485 模块，将 USB-TTL 连接到 ESP-01 的 TX/RX，或在代码中启用 `DEBUG_SERIAL1_ENABLE`（仅适用于引出 GPIO2 作为 TX1 的开发板）。

### RS485 通信失败

- 检查 MAX485 的 DE/RE 引脚电平是否正确。
- 检查波特率是否与从机一致（`config.h` 中默认为 115200）。
- 检查 A/B 线是否接反。

### MQTT 连接失败

- 检查 MQTT 服务器地址、端口、用户名和密码是否正确。
- 检查防火墙是否允许 ESP8266 访问 MQTT 端口。
- 查看 `TOPIC_STATUS` 最后一条消息中的 `status` 字段。

## 版本历史

- **v2.0**：优化帧解析逻辑，增加超时保护；增加命令黑名单过滤功能；完善 WiFiManager 配置流程。

## 许可证

本项目仅供学习和参考使用。
