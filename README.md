# Muggles' Wand - src

此仓库是[Muggles' Wand](https://github.com/zou-shui/MugglesWand)项目的**固件源码**子仓库。硬件平台：ESP32-S3（Arduino 框架）。构建系统：PlatformIO。如要自行修改源码，请先在VSCode安装插件PlatformIO。PlatformIO会自动识别工程并下载依赖库，随后即可编译工程。

## 桌面控制中心 4.4.1 配套固件

在本仓库根目录运行 `pio run -e esp32-s3-fh4r2` 构建 4.4 固件。默认使用上游内置模型（`legacy100-v1`），以 100 Hz 采样，取最近 100 个点识别手势。设备通过 `GET /api/capabilities` 分别报告约 1 秒的识别窗口（`inference_max_motion_ms=1000`）和 3 秒的训练采集上限（`capture_max_motion_ms=3000`）。

内置光绘为 MugglesWand、Star、Rainbow、Lumos 和 Nox。可将 `src/APP/pov-library.json` 与[控制中心的公开图案库](https://github.com/Zoneee/MugglesWand-Console/blob/99083aa244311581d357151ba62622af98201606/assets/pov-builtins.json)逐字节比对，并核对 `src/APP/APP_POVCatalog.h` 中的 `POV_LIBRARY_SHA256` 与 JSON 的 `pov_library_sha256` 一致。

`GET /api/device/config` 返回设备配置和各项密码是否已设置。在设置页选择查看密码时，控制中心通过 TCP 8080 发送 `config list`。请在可信网络使用，分享终端输出前移除敏感信息。

直接编译源码时，固件默认不填报模型和模型包的 SHA-256。若要在升级中保留模型、光绘或时长，请使用主仓库 `3.Software/4.GestureTrainer` 中的控制中心构建并保留部署目录。缺少可核验的模型包身份时，工具会停止需要保留原模型的升级。

## 通过局域网安装模型

基础固件可以按原有 OTA 流程安装。后续可由桌面控制中心通过局域网提交 V3 INT8 模型，设备重启并读回新模型身份后即可独立识别。公开默认模型仍可在没有可用个人模型时使用。接口、分区和升级要求见[局域网模型安装 v1](docs/model-install-v1.md)。

## 实机触发与运行诊断

电脑端「手势效果」支持执行已保存的手势绑定与临时试播草稿。两者都会执行功能和灯效。光绘模式先等约 200 毫秒静止，下一次挥动只播放一次，10 秒无挥动自动退出。单击底部按钮或使用工具停止可提前退出。

- `GET /api/runtime/status` 返回设备、启动标识、绑定版本、下一操作序号和运行快照。
- `GET /api/runtime/events?after=N` 按启动标识补读，每页最多 12 条。历史默认 256 条，内存不足时 64 条，断电清空。调试开关控制详细输出与保持唤醒，关闭后仍可读取事件。
- `POST /api/gestures/trigger`、`POST /api/gestures/preview`、`POST /api/effects/stop` 共用本次启动的操作序号。试播使用一个完整绑定行，不写 NVS。操作可能发出外部指令，须在可信网络使用。断线后只查回执，不自动重放。

## 网络模式

双击底部按钮在 AP（仅魔杖热点）与 STA（仅家庭 Wi-Fi）之间切换。已保存家庭网络时开机选择 STA，否则选择 AP。控制台命令 `network ap` 和 `network sta` 指定目标模式，旧命令 `ap`、`wifi` 分别指向同一目标。切换会断开网络会话。更改连接凭据后重启生效。

`GET /api/network/status` 读取本次启动的网络状态。`GET /api/network/events?after=0` 从最早保留的事件开始，每次最多取 8 条，下一次传入已读的最后序号。启动标识改变后从 0 读取。内存最多保留 64 条，断电后清空。

## 工程简介

源码按 `src/` 目录分为四大板块：

- **HAL** — 硬件抽象层：WS2812 灯带、ICM42670P 六轴 IMU、MAX17048 电池电量计、电源与按键管理。
- **Model** — TensorFlow Lite 手势识别：缓存IMU数据，在手势有效时对数据进行推理并发布推理结果。
- **Service** — 系统服务：EventBus 事件总线、Console 串口指令、BLE（NimBLE）、AP 热点 + Web 可视化界面、OTA 升级、低功耗睡眠
- **APP** — 用户应用层：将手势映射为具体功能，如 Lumos、BLE HID（键盘/鼠标/音量）、ESP-NOW 信号联动、POV 光绘、Home Assistant MQTT。可自行编写更多APP模块实现更多创意功能。

各层通过 EventBus 解耦：HAL 上报 IMU/按键事件，Model 发布手势推理结果，APP 监听并执行相应动作。

## OTA

固件支持以OTA方式更新，在 Console 中发送 ota 指令使魔杖进入 OTA 模式，连接魔杖热点并访问[192.168.4.1/update](http://192.168.4.1/update)即可上传固件进行更新。
编译好的固件在`.pio/build/esp32-s3-fh4r2/firmware.bin`
