# [Co] 语音闹钟系统：代码定位、修改与验收

这份说明对应 bread-compact-wifi / ESP32-S3。代码中新加说明使用 `[Co]` 标记，表示 Codex 添加。类名、变量名和协议字段不加标记。

## 1. 从哪里读代码

| 要理解或修改什么 | 文件 / 搜索入口 |
| --- | --- |
| 闹钟结构体、枚举和公开接口 | `main/alarm_manager.h`：`Alarm`、`AlarmType`、`AlarmState` |
| 相对和绝对时间计算 | `main/alarm_manager.cc`：`SetAlarm()` |
| NVS 保存与重启恢复 | 同上：`SaveLocked()`、`LoadLocked()` |
| 下一只闹钟的调度 | 同上：`ArmLocked()`、`TimerCallback()` |
| 响铃、播报、自动停止 | 同上：`TickLocked()`、`StopLocked()` |
| MCP 工具完整注册 | 同上：`RegisterMcpTools()`；在板级 `InitializeTools()` 中调用 |
| 非阻塞蜂鸣器驱动 | `main/my_buzzer/my_buzzer.h/.cc` |
| ASR 停止短语、TTS 完成事件 | `main/application.cc`：搜索 `HandleVoiceInput`、`OnTtsStopped` |
| 本地中文合成和停止音频 | `main/audio/local_tts.cc`；`Application::Speak()`、`StopAlarmSpeech()` |
| UTC 与时区的边界 | `main/ota.cc` 中 `settimeofday`；管理器 `Init()` 中 `TZ` |

旧的 `[t]` 单闹钟调度已迁移到 AlarmManager，避免两个定时器同时操作蜂鸣器。旧的 `alarm` / `alarm_cancel` JSON 入口仍兼容，但转发到新管理器。旧 NVS namespace `alarm` 中有效的单闹钟会在成功对时后迁移一次。

## 2. 时间、断电与冲突规则

- 系统时间戳保存 UTC，`TZ=CST-8` 表示北京时间；POSIX 时区符号和通常说的 UTC+8 相反。
- `3 分钟后` 保存 `time(nullptr) + 3 * 60`。
- `7:30` 使用 `localtime_r` 取得今天，再设置小时、分钟、秒，经过 `mktime` 转回 UTC；如果今天已过，增加一天。
- 每次设置和删除都会更新最近一次定时器。任务每 250ms 复核时间，应对 SNTP 向前/向后校时。
- 必须首次 SNTP 成功后才能设置新闹钟；没有网络、无法首次对时会明确返回错误，不把 1970 年当成当前时间。
- 断电期间仍然计入相对闹钟的目标时间；本设备没有带电池 RTC 时，重启后必须联网对时才能判断何时触发。
- 逾期不超过 60 秒的闹钟允许补响；逾期超过 60 秒的一次性闹钟移除，每日闹钟顺延到下一次，不会在联网后把几天前的提醒全部补响。
- 相同 `target_time` 覆盖旧闹钟，保留 ID；相对闹钟保留秒级时间，所以相隔几秒设置的“3分钟后”是不同闹钟。
- 同时到期的多个闹钟按序处理，一次只响一只；等待期间逾期超过 60 秒的会按上述策略跳过。
- 最多保存 32 只。自定义文本是 `char[32]`，最多 31 个 UTF-8 字节，通常可容纳 10 个汉字；超长直接报错，不截断汉字。
- NVS 使用 `alarms_v1/data`，存带版本的 JSON，更新成功 commit 后才替换内存列表；不会每 250ms 写 Flash。
- 不要用 `volatile bool` 作为并发同步；管理器使用 mutex，SNTP 状态使用 atomic。

## 3. 状态机

```text
IDLE
  └─ 目标时间到达 → RINGING_BUZZER
       ├─ NORMAL：短响 200 ms / 间隔约 2 秒，最多 10 秒；保持安静间隔以便语音停止
       └─ WAKEUP / MEDICINE / CUSTOM：蜂鸣 5 秒 → SPEAKING
            └─ 本地中文合成 → 合成结束通知 → 等本地队列和正在输出的音频排空
                 └─ 等 3 秒 → 再请求朗读

任何活动状态
  └─ 收到 / 停止 / 别吵了，或 self.alarm.stop，或超时 → IDLE
```

普通闹钟的总提醒窗口为 10 秒，每次调用 `BeepFor(200)` 短响，约每 2 秒一次，其他时间安静以便识别人声。鸣响节奏不再受原始 VAD 标志控制，避免蜂鸣器自身或环境噪声被误判为人声后，把后续蜂鸣一直推迟到结束。正常轮询时在第 0、2、4、6、8 秒各短响一次，第 10 秒自动结束。蜂鸣器的独立定时器限制每声长度，即使主任务繁忙也不会把一次短响变成持续响。`StopAlarm()` 会取消当前鸣响并使旧播报请求失效。

任务使用 `esp_timer_get_time()` 计时，普通闹钟上限 10 秒，起床/吃药/自定义语音闹钟上限仍为 60 秒；后者先蜂鸣 5 秒，再重复语音。SNTP 校时不会把期限延长。专用任务通过通知等待，不在 MCP 回调或 esp_timer 回调内循环等待。MCP 保存 NVS 仍有短暂 Flash 操作开销，但不会等待响铃结束。

## 4. 蜂鸣器接口

```cpp
// [Co] 这些调用立即返回，不阻塞当前任务等待声音结束。
buzzer->BeepFor(5000);
buzzer->StartContinuousBeep();
buzzer->Stop();
```

`BeepFor` 重复调用会重新计时；`StartContinuousBeep` 会取消自动关闭；`Stop` 拉高 GPIO14 并取消定时器。驱动内部以锁保护电平、`is_on_` 和关闭截止时间，旧回调不能关掉刚启动的新一次鸣响。

兼容保留的 `Beep()` 仍然阻塞，闹钟模块完全不使用它。不要在中断里调用这些使用 mutex 的接口，也不要在驱动外直接写 GPIO14。

## 5. MCP 调用示例

以下对象是 `tools/call` 的 `params`，通过现有 WebSocket 的 `type:mcp` 包裹发送；不是另一条 MCP 连接。

绝对时间包含 `hour`、`minute`、`second`。用户未说秒时必须传 `second:0`；用户说出秒时，必须传对应的 `second`。相对时间由 `duration_minutes` 和 `duration_seconds` 相加组成，支持“10 秒后”和“1 分 30 秒后”。

```json
{"name":"self.alarm.set","arguments":{"is_relative":true,"duration_minutes":3,"duration_seconds":0,"type":"normal"}}
```

```json
{"name":"self.alarm.set","arguments":{"hour":7,"minute":30,"second":0,"type":"wakeup","repeat_daily":true}}
```

```json
{"name":"self.alarm.set","arguments":{"hour":20,"minute":0,"second":0,"type":"medicine"}}
```

```json
{"name":"self.alarm.set","arguments":{"is_relative":true,"duration_minutes":10,"duration_seconds":0,"type":"custom","custom_text":"该买票了"}}
```

查询 `self.alarm.query` 和停止 `self.alarm.stop` 没有参数；删除示例：

```json
{"name":"self.alarm.delete","arguments":{"hour":7,"minute":30}}
```

查询返回列表里有 UTC `target_time` 和可直接阅读的 `local_time`，类型数字依次为 0普通、1起床、2吃药、3自定义，状态数字依次为 0空闲、1蜂鸣、2播报。删除会匹配所有该本地时分的未来闹钟（不同日期也匹配）；停止只结束本次响铃，不删除其他未来闹钟。每日重复仅允许用于绝对时间。

## 6. 本地中文语音提醒

闹钟使用 ESP-SR 中文 TTS 在设备上直接合成，不再把“请只朗读……”发送到 `listen/detect` 唤醒词接口。
`detect` 不支持长文本，服务器报 `Detect is only for wake words` 正是旧实现的问题。

启用 menuconfig 中 **Local alarm speech → Synthesize Chinese alarm reminders locally**
（`CONFIG_ALARM_LOCAL_TTS_ENABLED`）；bread-compact-wifi / ESP32-S3 默认启用。
默认资源包会包含约 2.94 MB 的 `tts_voice.dat`，与字体、唤醒模型一起写入原有 assets 分区。
不改变分区表，不需要云端 TTS 地址、API Key 或额外的语音服务。
自定义资源包也必须包含同名音色文件，并保证数据指针 4 字节对齐。
更新资源前会取消本地合成，等合成任务退出后才解除分区映射。

在 ESP-IDF 终端、工程根目录执行：

```powershell
idf.py -B build-emqx -p COM4 flash monitor
```

首次升级必须使用 `flash`，同时烧录 app 和 `generated_assets.bin`；仅 `app-flash` 无法安装音色资源。
找不到音色时会记录 `Missing/unaligned tts_voice.dat`，随后按 3 秒间隔重试，闹钟仍遵守 60 秒上限。

`Speak(text, alarm_generation)` 提交到独立的 `local_tts` 任务。
中文 UTF-8 文本合成为 16 kHz、16 bit、单声道 PCM；本板喇叭为 24 kHz，因此通过独立的流式线性插值器转换后，
送入原音频输出队列。每个音频块最多 60 ms，队列有长度限制，主任务不会同步等待整段合成。
合成结束后通知 AlarmManager；等排队及正在写入 I²S 的声音都结束，再间隔 3 秒重复提醒。

支持中文提醒文本和数字，使用乐鑫本地音色，不使用小智聊天的云端音色。
提醒内容不是固定短语，但闹钟的自定义文本仍沿用现有 31 个 UTF-8 字节上限（通常约 10 个汉字）。
非中文及生僻字的读音效果需要真机确认。

停止闹钟会立即使该次合成和排队音频失效，并清除音频队列；已提交硬件输出的一小块声音可能继续至块尾。
旧闹钟任务、完成通知和音频不能影响新闹钟。播放本地提醒时会屏蔽聊天服务器的 TTS 音频，避免两路混播。

本地播报不依赖语音服务器连接。闹钟的首次设置、重启后的时间恢复仍要求对时。
语音说“收到”“停止”“别吵了”依赖现有云端 ASR 返回识别文本，**离线播放不代表离线语音识别**。
播报期间若语音通道已打开，会保持 realtime 上传；识别效果仍受 AEC、蜂鸣器和喇叭回声影响。
APP 的 `stop_alarm` 继续生效；普通闹钟最多 10 秒，语音闹钟最多 60 秒。双击音量减针对跌倒提醒，不等同于停止普通闹钟。

主机回归测试：`python scripts/local_tts_test.py`。
测试覆盖实际合成任务代码的分块、重采样、取消、失败清理和真实音色资源的打包与对齐；
ESP-SR 引擎、I²S 发声效果仍需烧录后真机验证。

### 本地播报崩溃修复

2026-12-05 的 `build-emqx/log/idf_py_stdout_output_19884` 中，两次“吃饭啦”提醒都出现
`StoreProhibited` 并重启。固件 ELF 的 SHA256 前缀为 `59ae70978`，与保留的崩溃版本匹配。
地址解析定位到旧 `LocalTts::Run()` 重采样后的 `output.resize(output_count)`，在释放内存时发现堆损坏。

修复版移除了本地提醒中向外部重采样函数传递裸输出缓冲区的路径，改用 `main/audio/pcm_resampler.h`。
它通过受容器管理的输出逐个生成采样点，跨分块保存采样相位，最后补齐尾部采样；
每次输入最多 960 个点（60 ms），不修改普通聊天原有音频转换。
新增主机测试直接执行转换器，不再模拟重采样结果，并检查满幅 PCM、已知采样值、分块一致性和输出时长。
崩溃版本 ELF 和日志保留在 `build-emqx/local-tts-crash-backup`，可用于继续核对旧堆栈。

## 7. 服务端角色设定示例

```text
用户要求设置、查询、删除闹钟时，使用 self.alarm 对应工具，不要只口头答应。
“几分钟后”设 is_relative=true，“几点几分”使用北京时间 hour/minute。
起床用 wakeup，吃药用 medicine，其他任务用 custom 并填写简短中文提醒。
用户明确说“停下”“停下来”“我知道了”“不用说了”“不用提醒了”“收到”“停止”“别吵了”“关闭闹钟”等，表示知道提醒或要求停止当前提醒时，立刻调用 self.alarm.stop，不再生成回答。
```

不要写“只要有闹钟在响就调用 stop”，否则模型可能在触发提醒时主动关闭它。角色设定也不能保证云端不发任何回复，设备端增加 ASR 拦截、abort 和迟到 TTS 抑制用于降低这个问题。

## 8. 小白验收步骤

1. 在 ESP-IDF 终端执行 `idf.py build`，再执行 `idf.py -p COMx flash monitor`。
2. 看启动日志：四个 `MCP: Add tool: self.alarm.*`、`Alarm: Ready`，联网后应出现 `Alarm: SNTP synchronized (UTC)`。
3. 先设置“1分钟后普通闹钟”，用 query 查看 `local_time`。未对时出现错误是预期行为，应先检查网络和 NTP UDP123 访问。
4. 到点看到 `Triggered ... RINGING_BUZZER`，GPIO14 应为低电平。说“收到”，确认 `Stopped; state=IDLE` 和 GPIO14 高电平。停止时应仍可继续普通聊天。
5. 不发停止命令，验证普通闹钟在 10 秒内结束。短响之间应有安静间隔，期间说“停止闹钟”，检查 `Alarm: Voice stop accepted` 和 `Stopped; state=IDLE`。
6. 设置起床、吃药、自定义闹钟（如“吃饭”），确认先响5秒；随后应看到 `Local alarm speech requested`、`LocalTts: Speaking locally` 并听到中文提醒。若提示缺少音色，使用 `flash` 同时更新资源分区。
7. 验证每次播完间隔约3秒，没有多个播报叠加；等待未响应的警报最多60秒。检查停止后无旧播报恢复，普通聊天仍可使用。
8. 设置两分钟后的闹钟，断电重启并联网对时，再 query；确认 ID、目标时间和文本恢复。
9. 同时设置普通与每日闹钟，测试覆盖、delete 和 stop 的区别；自定义文本输入超过31字节应得到明确错误。
10. 将以上过程连续执行数轮，观察 heap 日志、Guru Meditation、abort、看门狗以及网络断开情况。尚未上板实测前不能把编译通过等同于语音全链路通过。

## 9. 想改变行为时改哪里

- 改最长响铃、短响和间隔：`main/alarm_policy.h` 中的 `DurationUs()` 和 `BuzzerPattern`。
- 改前置蜂鸣：`BeepFor(5000)` 和 `next_speech_us_` 的 `5 * kSecond` 一起修改。
- 改播报间隔：`next_speech_us_ = monotonic + 3 * kSecond`。
- 改固定话术：`TickLocked()` 中 `WAKEUP`、`MEDICINE` 对应字符串。
- 增加停止短语：`main/alarm_policy.h` 中的 `IsStopPhrase()`；支持常见标点、称呼、礼貌前缀、语气词和多条确认/停止短句的组合，但要求整句话都符合停止语义，避免“不要停止闹钟”“我还不知道”等被误判。
- 增大自定义文本：同时修改 `Alarm::custom_text`、加载校验、MCP 描述和存储长度限制。
- 改时区：修改 `Init()` 的 TZ；持久化 UTC 不变，但每日闹钟重新解释为该时区的本地时分。


## 10. 音量按键与响铃期间的语音停止

当前 bread-compact-wifi 的音量加是 GPIO40，音量减是 GPIO39，两者均为内部上拉、低电平有效：
按键一端连接 GPIO，另一端连接 GND；松开为高电平，按下为低电平。
短按松开后每次加/减 10；长按约 1.5 秒分别设置 100/0。
引脚定义在 `main/boards/bread-compact-wifi/config.h`，动作在同目录 `compact_wifi_board.cc`。

这两个键调整的是 I²S 扬声器（聊天和本地 TTS）的音量，不会改变 GPIO14 有源蜂鸣器的响度。
蜂鸣器当前只用 GPIO 高/低电平开关，没有独立音量控制。

启动时会打印 `Volume keys: UP GPIO40=1, DOWN GPIO39=1; active LOW, released HIGH`。
按下和松开分别打印 `pressed, level=0`、`released, level=1`，真正调节后打印 `speaker volume=...`。
如果松开时仍是 0，应检查短路、四脚按键是否误接到了原本就导通的一对，以及 GPIO 编号。
旧日志有开机约 1.7 秒后同时设置音量 0 和 100 的记录，与按键被判为持续按下相符；
修复版对启动时处于低电平的按键，等它先松开后才允许长按调节，避免开机误静音/满音量。
按键回调只投递任务，音量保存与 OLED 更新在主任务执行。

响铃时使用独立的 `StartAlarmListening()` 入口发送 `listen/start/realtime`，麦克风已运行时也会更新服务端模式。
不再借用按住说话的 manual 模式；释放 GPIO47 按键不会结束闹钟的语音监听。
闹钟期间屏蔽聊天服务器的 TTS，保留本地提醒，避免聊天回复进一步遮盖人声。
普通闹钟使用固定的短响/静音窗口，VAD 误判不会再压制后续鸣响；识别到完整停止短语才提前结束。

响铃期间无需先说唤醒词，建议直接在安静间隔说：

- 收到
- 停止
- 别吵了
- 关闭闹钟 / 停止闹钟 / 关掉闹钟
- 关闭提醒 / 停止提醒
- 停一下 / 停下 / 停下来
- 我知道了 / 知道了 / 我已经知道了 / 明白了
- 不用说了 / 别说了 / 不用提醒了 / 不用再提醒了

也接受“小智，停下来吧！”“请你停下来，谢谢。”“不用说了，我知道了。”“好了，不用提醒了。”等组合句。以上适用于普通、起床、吃药和自定义语音闹钟，只停止当前闹钟，不删除未来闹钟。
必须收到云端 ASR 的文字结果才能语音停止；断网、环境噪声或麦克风接线问题仍会影响识别。
本板麦克风没有扬声器参考输入，不能仅开启 AEC 就消除独立蜂鸣器的声音，需靠安静间隔与接线/结构改善。

回归测试：`python scripts/alarm_controls_test.py`。
测试直接编译生产代码中的监听处理函数，覆盖已有/新建通道、实时模式、迟到取消、释放说话键和本地播报共存，
并验证 10 秒期限、五次重复鸣响、静音间隔及停止短语；真实按键电平和云端 ASR 效果需烧录后验证。


### 普通闹钟只响一声的回归修复

旧策略在人声标志为真时反复推迟下一声。持续噪声或蜂鸣器被麦克风拾取时，会造成第一次短响后一直静音，
但闹钟仍保持活动，直到 10 秒期限才结束。主机复现确认旧策略在人声标志持续为真时十秒内只响一次。
修复版将鸣响节奏与原始 VAD 解耦，保留每声之后的安静窗口和实时语音停止通道。

每次响铃打印 `Normal alarm beep id=... elapsed_ms=... duration_ms=200`。
结束日志增加 `reason`，例如 `normal alarm 10s timeout`、`voice stop`、`stop command`、`active alarm deleted`。
`Abort server speech stream` 只表示取消服务器播报；`AudioCodec: Set output enable to false` 是喇叭空闲省电，均不是设备重启。


### 语音闹钟的自然语言停止

旧日志 `build-emqx/log/idf_py_stdout_output_38664` 中，ASR 已经返回“不用说了，我知道了。”，
但原匹配器不认识这句话，导致吃饭提醒继续重复。
新版直接在 ASR 回调匹配常见确认/停止短句，不依赖 LLM 再下发工具。
匹配器支持多个停止短句连在一起、称呼、礼貌前缀和语气词；仍会拒绝否定、将来时间和无关内容。

匹配到之后，`AlarmManager::HandleVoiceInput()` 对所有活动闹钟调用同一停止链路：
立即使 LocalTts 的当前代次失效、关闭普通蜂鸣通道、清除待完成/重复标志并复位当前闹钟状态。
主任务随后停止语音、清空排队音频，旧播报及完成通知不能重新启动这次提醒。
已经提交到硬件的极短音频尾部可能播放到块尾。
日志应出现 `Voice stop accepted: ...` 和 `Stopped; state=IDLE reason=voice stop ...`。

新增回归测试 `python scripts/alarm_voice_stop_test.py`，直接运行生产代码中的停止方法和本地合成任务，
覆盖起床、吃药、自定义三类提醒在合成前、合成中、合成结束但音频仍排队时的语音停止，
同时检查音频队列作废、旧重复请求失效、未来闹钟保留及否定句不误停。
测试中的 ASR、I²S 和 ESP-SR 引擎采用替身；真实麦克风识别和发声效果需烧录后确认。
