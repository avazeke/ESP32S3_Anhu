# APP 确认跌倒告警

适用于启用 `CONFIG_BUSINESS_MQTT_ENABLED` 的 `bread-compact-wifi` 固件。
APP 收到告警时只保存、展示；用户点击“确认已安全”或“标记已确认”后才发送命令。

## 主题和命令

设备上报告警：`anhu/v1/devices/<device_id>/events/fall`。
`fall_detected` 和 `manual_help` 每次触发都会生成新的 `event_id`，设备保存当前正在提醒的 ID。

APP 下发主题：`anhu/v1/devices/<device_id>/commands`，QoS 1，Retain 必须关闭。
以下编号、时间仅为格式示例，实际由 APP 动态生成：

```json
{
  "event_id": "xiaozhi-001-123456789-1000000",
  "request_id": "app-1796436000000-a1b2",
  "action": "acknowledge_fall",
  "expires_at": 1796436010
}
```

- `event_id`：原样使用本次告警中的 ID，不要重新生成；不能为空，最长 128 字节。
- `request_id`：每次用户操作生成一个新编号；同一次操作重试保持不变。最长 96 字符，只允许英文字母、数字、`-`、`_`。
- `action`：固定为 `acknowledge_fall`。
- `expires_at`：必填整数，使用发送时的 Unix 秒时间戳加 10 秒，不能使用毫秒。
  设备未对时或当前时间已达到有效期时拒绝执行；获取跌倒状态锁后会再次检查期限。

设备只解除 ID 匹配的当前跌倒/求助提醒：关闭跌倒蜂鸣循环、清除提醒状态、复位跌倒检测。
普通闹钟与跌倒提醒分别控制同一个蜂鸣器；普通闹钟同时响铃时，确认跌倒不会停止普通闹钟。
`stop_alarm` 仍然只处理普通闹钟。

## 回执与状态同步

APP 应先订阅 `anhu/v1/devices/<device_id>/replies/<request_id>` 再发布命令。
设备完成解除后返回 QoS 1、Retain 关闭的成功回执：

```json
{
  "request_id": "app-1796436000000-a1b2",
  "device_id": "xiaozhi-001",
  "ok": true,
  "message": "fall alert acknowledged; reminder stopped",
  "timestamp": 1796436001
}
```

APP 收到 `ok: true` 后才将操作标记为“已处理”。MQTT 发布成功并不表示设备已经执行。
拒绝时仍向对应回执主题发送 `ok: false`，`message` 描述原因，例如 ID 不匹配、期限无效或设备未对时。

设备同时向 `events/fall` 上报 `event: "fall_acknowledged"`，其中 **`event_id` 与原告警相同**，
并保留 `device_id`、`timestamp`、`peak_g`、`peak_dps`、`angle_deg` 字段。
其他 APP 可用这个 ID 更新对应告警，不能把该事件当作新的跌倒。
本地按键解除时仍上报 `fall_cancelled`，也沿用原告警 ID。

相同 `request_id` 最近 64 条回执会重放，不再次操作硬件；已执行成功的请求即使重试时过期，
也只重放原回执。不同 APP 用不同请求号确认最近已确认的同一事件时，设备返回成功且不重复上报事件。
这些重试不会停止后来新触发的告警。状态和去重记录存储在内存中，设备重启后清空。

## 验证

在工程根目录运行 `python scripts/fall_acknowledgement_test.py`。
测试编译实际 MQTT、跌倒监控、检测器和蜂鸣器源码，以本机替身模拟 RTOS、GPIO、MQTT 传输与时间，
覆盖 ID 匹配、有效期、未对时、分片消息、Retain 过滤、重复请求、多 APP、普通闹钟共存及本地按键解除。
需要本机 `g++` 和 ESP-IDF 自带的 cJSON 源码，支持 `--cxx`、`--idf-path` 参数。

烧录后可长按 BOOT 发起手动求助，使用上报中的实际 `event_id` 做端到端验证，随后再验证自动跌倒路径。
旧固件不支持 `acknowledge_fall`。
