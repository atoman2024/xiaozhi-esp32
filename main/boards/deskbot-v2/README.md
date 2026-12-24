# 小歪 V2（OpenDeskBotV2）小智固件

适用于 ESP32-S3、16 MiB QIO Flash、8 MiB Octal PSRAM 的小歪 V2 定制主板，不适用于旧 XIAO 版。首次刷写前请核对主板与摄像头批次。

## 构建和刷机

在仓库根目录执行。ESP-IDF 最低为 v6.0.1，推荐 `release/v6.1`。按需选择一个变体构建：

```sh
python3 scripts/build.py deskbot-v2 --name deskbot-v2 --language zh-CN
python3 scripts/build.py deskbot-v2 --name deskbot-v2-emote --language zh-CN
# 仅限采用下文原厂 v0.9 接线的设备；--zip 生成下载包。
python3 scripts/build.py deskbot-v2 --name deskbot-v2-official-v09 --language zh-CN --zip
python3 scripts/build.py deskbot-v2 --name deskbot-v2-emote-official-v09 --language zh-CN --zip
```

| 变体（`board.name`） | 显示 | 云台运动 |
|---|---|---|
| `deskbot-v2` | 标准 LVGL：状态栏、对话字幕、表情。 | 关闭 |
| `deskbot-v2-emote` | EmoteDisplay：全屏动态表情，无 LVGL 状态栏和照片预览。 | 关闭 |
| `deskbot-v2-official-v09` | 标准 LVGL。 | 原厂 v0.9 接线 |
| `deskbot-v2-emote-official-v09` | EmoteDisplay。 | 原厂 v0.9 接线 |

四个变体共用 `board.type=deskbot-v2`，各有独立固件名，不应跨变体做仅更新应用的 OTA。现有 Emote 资源默认规格为 `320_240`，须在两种显示模式上分别检查实屏的四角、颜色、方向和裁切。

两种变体都可向已配置视觉服务的小智会话提供 `self.camera.take_photo`；仅 LVGL 同时显示本地照片预览。未检测到支持的相机时仍可配网和语音对话，不发布相机工具。相机存在但暂时无法出帧或视觉服务不可用时，该次请求失败，不阻塞播放或停止指令。

两个变体都继承项目的 [16 MiB 分区表](../../../partitions/v2/16m.csv)（首 OTA 槽 `0x20000`、每槽 `0x3f0000`、8 MiB 资源分区）以及 ESP32-S3 的 QIO、Octal PSRAM 默认配置。原厂的应用分区和数据布局不同；从原厂迁移前备份原厂固件和数据，再用 `idf.py -p <串口> erase-flash` 擦除旧布局和配置。

首次迁移或切换界面变体时，使用所选变体的完整镜像（`build/merged-binary.bin`，地址 `0x0`），或在构建完该变体后运行 `idf.py -p <串口> flash monitor`，连同分区表和资源一起刷入。不要用原厂 PC 客户端仅写原应用分区。两次构建会复用同一个 `build/`，如需保留两份完整镜像，在构建下一变体前另存当前产物。

## Wi-Fi 和小智云

两个变体都以 `WifiBoard` 直连小智云为目标。没有保存的网络时，默认进入热点配网；用手机等设备连接小歪提示的热点，在浏览器打开提示的网址，配置可联网的 2.4 GHz Wi-Fi。联网后按设备提示到[小智控制台](https://xiaozhi.me/)绑定。WebSocket 或 MQTT/UDP 由云端配置决定，不由显示变体决定。初次配网、云对话和设备语控不依赖原厂桌面应用或本地 PC 服务；USB 用于供电和维护，不兼容原厂 USB/LAN 媒体及控制协议。

单击可用的 BOOT 键开始或打断对话，长按重新配网。播放时可用按键或已配置的唤醒词触发打断；这不等于无需唤醒词的普通说话可打断播报。两种变体默认关闭设备端和服务端 AEC，保留标准 S3 AFE；PDM 双槽并不提供扬声器参考。

验证免唤醒词抢话时，须先确认目标账号、智能体及服务端支持 AEC 和实时对话；服务端试验必须用带时间戳的 MQTT/UDP 音频或 WebSocket v2（非 v1/v3）。检查服务可将上下行时间戳关联到同一轮播放，并在两种变体上实测 TTS 独播不自触发、用户单说能识别、真实双讲能及时停掉旧 TTS 且不吞掉新指令的开头。

## 硬件连线

| 外设 | 信号和 GPIO |
|---|---|
| ST7789P（无触摸） | SCK 4、MOSI 5、CS 6、DC 7；RST 和背光接 3.3 V，无 GPIO 调光。SPI 模式 3，初始 40 MHz；横屏 284×240，反色、交换 X/Y、镜像 X、偏移 0/0。 |
| PDM 麦克风 | CLK 1、DATA 2；输入 16 kHz。 |
| NS4168 功放 | DOUT 40、BCLK 41、LRCK 42；输出 24 kHz。使能 GPIO45 高有效，也是启动绑带脚。 |
| OV2640 / OV3660 | XCLK 14、SIOD 9、SIOC 10；D0–D7（Y2–Y9）= 39/18/8/17/38/47/21/13；VSYNC 11、HREF 12、PCLK 48，无 GPIO PWDN/RESET。默认水平和垂直均翻转，校正倒装 180°；两种镜头需分别确认能正常出帧。 |
| BOOT / 原生 USB | BOOT 为 GPIO0，实物可达性需确认；GPIO19/20 保留给 USB。 |
| 舵机 | GPIO15/16，X/Y 归属须核对实物，见下节。 |

## 舵机与共享动作

[原厂 v0.9](https://github.com/ai-maker-lab/OpenDeskBotV2/blob/63ab834e769454052693c3eb6d5c17c790b29928/hardware/firmware/deskbot_config.h)和 PCB 图支持 **X（水平）= GPIO16、Y（俯仰）= GPIO15**。[另一台 Brufik V2 的实测修订](https://github.com/OpenDeskBot/brufik_in_one_v2/commit/8973b5b8eedd088b74988452f963f50bfe2cdd33)使用 **X=GPIO15、Y=GPIO16**，还修订了两轴方向。没有可据以区分这两种接法的 PCB 版本号；不能只看“小歪 V2”就判定接法。

带 `official-v09` 后缀的镜像在构建时启用 `CONFIG_DESKBOT_V2_OFFICIAL_V09_HEAD`，只按上述原厂接线工作，刷写后无需编辑配置。该选项不会识别实物批次，也不代表实机验证。普通镜像不配置舵机 PWM，只公开停止和只读状态；接线未知或非原厂布线时选普通镜像。没有远程开启开关。即使选择原厂镜像，也不会在开机时发脉冲或回中；首次有效运动请求前保持零占空比。PWM 停止不等于切断舵机供电。

原厂 v0.9 的 [PWM 校准](https://github.com/ai-maker-lab/OpenDeskBotV2/blob/63ab834e769454052693c3eb6d5c17c790b29928/hardware/firmware/head.cpp#L33-L54)和[角度定义](https://github.com/ai-maker-lab/OpenDeskBotV2/blob/63ab834e769454052693c3eb6d5c17c790b29928/hardware/firmware/head.h#L9-L48)为：X 正向，0–180° 映射 1000–2000 µs；Y 先做 `180 − 逻辑角` 再映射 500–2500 µs；两轴中位均为 1500 µs，50 Hz、14 bit。软件继续在原厂行程两端各留 3°，允许 X 23–157°、Y 81–107°，保留空闲释放、热预算、断连停止和过温禁止。

若制作不同接线的本地镜像，先记录实物批次、轴归属、增大脉宽的方向、中位和装壳后的无碰撞行程；在本地 `config.h` 变更 `SERVO_X_GPIO`、`SERVO_Y_GPIO`，按实测调整方向、脉宽和角度限位，保留行程余量，然后仅为该批次在普通变体中开启 `DESKBOT_SERVO_AXIS_MAPPING_VERIFIED`。原厂变体会在编译时拒绝不符的 GPIO。

两个变体的云台行为相同。`self.head.get_status` 报告指令角度与状态，不提供姿态反馈；`self.head.stop` 默认取消当前和排队动作并停止两路 PWM，重新联网不会重放取消的动作。解锁后，`self.head.set_angle` 和 `self.head.play_action` 的成功仅表示已接单，不代表已到位。`self.head.play_action` 使用以下 19 个 [原厂预设名](https://github.com/ai-maker-lab/OpenDeskBotV2/blob/1cf5050ee63b1fe4cae6b7815e565a0955f15bd6/service/data/global/servo.json)，不复制原厂动作时间线：

- `center`、`look_left`、`look_right`、`look_up`、`look_down`
- `look_upper_left`、`look_upper_right`、`look_lower_left`、`look_lower_right`
- `nod_head`、`nod_head_fast`、`nod_head_slow`、`shake_head`、`shake_head_fast`、`shake_head_slow`
- `clockwise`、`counterclockwise`、`dj`、`go_play`

`self.deskbot.get_thermal` 只读片上温度和保护状态，不代表环境或舵机温度。默认连续 30 秒达到 70 °C 后，先锁存功放静音，再禁止两路舵机 PWM，进入 10 分钟定时深睡。温度阈值与舵机空闲设置不开放给云端语音工具。
