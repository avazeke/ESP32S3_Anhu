# MyBuzzer 蜂鸣器驱动学习与修改指南

> [Co] 本文保留早期驱动学习内容。当前版本由闹钟管理器控制，上电默认静音；新增非阻塞接口与验收步骤见 [闹钟系统说明](alarm_system_guide.md)。当前板型 GPIO15 是扬声器 I2S 时钟，不可按下文旧示例改作蜂鸣器。

本文档对应当前 `bread-compact-wifi` 板型和 ESP32-S3 配置。蜂鸣器接在 GPIO14，硬件为**低电平有效**：GPIO 输出 `0` 时响，输出 `1` 时停止。

## 先找三个位置

| 目的 | 文件 | 关键内容 |
| --- | --- | --- |
| 修改接线引脚 | `main/boards/bread-compact-wifi/config.h` | `MY_BUZZER_GPIO` |
| 修改驱动行为 | `main/my_buzzer/my_buzzer.cc` | `Init`、`TurnOn`、`TurnOff`、`Beep` |
| 决定上电后做什么 | `main/boards/bread-compact-wifi/compact_wifi_board.cc` | `InitializeTools()` 中的 `my_buzzer_` 初始化代码 |

## 当前上电流程

1. `CompactWifiBoard` 构造时调用 `InitializeTools()`。
2. `MyBuzzer(MY_BUZZER_GPIO)` 只保存 GPIO 编号，不访问硬件。
3. `Init()` 调用 `gpio_config()`，把 GPIO14 设为输出，并输出高电平使蜂鸣器默认关闭。
4. 板级代码紧接着调用 `TurnOn()`，输出低电平。因此完成 GPIO 配置后蜂鸣器会持续鸣响。

将“默认关闭”放在驱动层、将“上电后要响”放在板级层，是为了让驱动能被其它板型复用。以后换板或改变产品提示行为，只需改板级代码，不必改变通用驱动的安全默认状态。

## 驱动关键代码

`main/my_buzzer/my_buzzer.cc` 中的两个常量定义了电平与物理动作的关系：

```cpp
constexpr uint32_t kBuzzerOnLevel = 0;
constexpr uint32_t kBuzzerOffLevel = 1;
```

`TurnOn()` 先成功写入低电平，再把 `is_on_` 更新为 `true`；`TurnOff()` 的顺序相同。这样 `Toggle()` 和 `IsOn()` 的软件状态始终对应实际 GPIO 输出。若你的模块改为高电平有效，只需交换这两个常量的值，其他 API 不需要改。

`Init()` 的 `pin_bit_mask = (1ULL << gpio_)` 是 GPIO 位图。`1ULL` 是 64 位无符号整数，适合 ESP-IDF 的 GPIO 掩码类型；不要写成 `1 << gpio_`。

## 常见功能改法

### 上电后持续响（当前实现）

在 `InitializeTools()` 保留下面两行：

```cpp
my_buzzer_->Init();
my_buzzer_->TurnOn();
```

蜂鸣器会一直响，直到项目中某处调用 `TurnOff()`。

### 上电提示音后关闭

将 `TurnOn()` 改为：

```cpp
my_buzzer_->Beep(300);
```

它会响 300 ms 后关闭。`Beep()` 内部调用 `vTaskDelay(pdMS_TO_TICKS(duration_ms))`，会阻塞当前任务，因此只适合启动提示、简单测试等允许等待的场景；不能在中断回调中调用。

### 改为按键控制

在合适的按键回调中调用：

```cpp
my_buzzer_->Toggle();
```

不要在驱动外部直接调用 `gpio_set_level(MY_BUZZER_GPIO, ...)`。这样会绕过 `is_on_`，导致 `Toggle()` 判断错误。

### 改接到其他 GPIO

只修改 `config.h`：

```cpp
#define MY_BUZZER_GPIO GPIO_NUM_15
```

确认新引脚没有被 Flash、PSRAM、显示屏、I2C 或其它板载外设使用。改完执行 `idf.py build`；烧录后通过日志确认有 `My Buzzer is ON after power-up`。

## 调试清单

1. 确认蜂鸣器模块的 `GND` 与 ESP32-S3 共地，电源电压满足模块规格。
2. 确认模块控制脚接到 `MY_BUZZER_GPIO`，并确认模块确实是低电平有效。
3. 若日志显示初始化成功却不响，用万用表测 GPIO14：当前持续鸣响模式下应接近 0 V，关闭后应接近 3.3 V。
4. 若一上电在应用日志出现前短暂发声，这是芯片复位阶段 GPIO 尚未由软件接管的硬件现象；本驱动能保证的是 `Init()` 完成后输出稳定电平。若必须消除复位瞬态，需要根据模块电路增加合适的上拉/下拉电阻或外部使能控制。

## 构建与验证

```powershell
idf.py build
idf.py -p COMx flash monitor
```

预期启动日志包含：

```text
I (...) MyBuzzer: Initialized on GPIO14 (active low)
I (...) CompactWifiBoard: My Buzzer is ON after power-up on GPIO14
```
