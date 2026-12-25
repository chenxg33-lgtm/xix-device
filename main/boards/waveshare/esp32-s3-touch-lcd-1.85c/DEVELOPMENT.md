# 桌面副屏：编译、刷机和排查

适用：V1 硬件，Windows，ESP-IDF 6.1。

## 编译

首次编译，或换过唤醒词、门槛之后：

```powershell
python scripts/build.py waveshare/esp32-s3-touch-lcd-1.85c --name esp32-s3-touch-lcd-1.85c-desk-v1 --language zh-CN --wake-word "custom:ni hao ai rui si=你好艾瑞斯;ai rui si=艾瑞斯;ai ri si=艾瑞斯;ai rui shi=艾瑞斯"
```

之后只改代码时用 `idf.py build`，新增过文件或改过 Kconfig 先跑 `idf.py reconfigure`。

- 先设 `CMAKE_NINJA_FORCE_RESPONSE_FILE=ON` 和 `PYTHONUTF8=1`，否则 Windows 上可能因命令行过长或中文编码失败。
- 叫醒默认用 `wake_word.xwn`（开关 `BUILTIN_WAKE_NET`），下面两条只在退回 MultiNet 时有用。显示和发给服务端的名字仍取自唤醒词设置的最后一项。
- 唤醒词和门槛从资源包读取，改了要连资源包（0x800000）一起刷。
- 默认门槛（`CUSTOM_WAKE_WORD_THRESHOLD`）和窗口（`CUSTOM_WAKE_WORD_DURATION_MS`）在 `main/Kconfig.projbuild`。`sdkconfig` 和 `build/xiaozhi-build.sdkconfig.defaults` 里的旧值会盖过它们，改默认值后要删掉旧行。

## 刷机

只分段刷。不要从 0x0 整段写，也不要 `erase_flash`：NVS（0x9000 到 0xCFFF）里有 Wi-Fi、令牌、音量和勿扰设置。

| 地址 | 文件 | 什么时候刷 |
| --- | --- | --- |
| 0xd000 | `ota_data_initial.bin` | 每次 |
| 0x20000 | `xiaozhi.bin` | 每次 |
| 0x800000 | `generated_assets.bin` | 唤醒词、门槛、资源包里的字体或图片变了 |

```powershell
esptool --chip esp32s3 --port COMx write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0xd000 build/ota_data_initial.bin 0x20000 build/xiaozhi.bin
```

- 刷机和 `chip-id` 都会让板子重启。
- USB 麦克风开着时串口会消失，先在麦克风页关掉。

## 日志里看什么

| 日志 | 含义 |
| --- | --- |
| `Using the wake word of the firmware` / `Using trained wake word N` | 正在用自带的还是自己训练的网络 |
| `Wake word heard, score … of …` | 唤醒命中，得分和门槛 |
| `Like the wake word … but too quiet` | 得分够了，但声音没有明显高于背景，不算喊名字；`level` 是声音，`room` 是背景 |
| `Closest sound in 10 s: … of …` | 10 秒里最像名字的声音得几分，用来看差多少没认出 |
| `Custom wake word detected … prob=` | 没有网络、退回 MultiNet 时的命中 |
| `Capturing while connecting` | 已响提示音并开始录音，同时在连服务器 |
| `WebSocket handshake done, cost=` | 连服务器用了多少毫秒，几千就是网络慢 |
| `Nobody is speaking` | 没人说话，自动结束对话 |
| `Conversation over, going dark/staying lit` | 对话结束后马上息屏，还是回到原来的页面 |
| `Screen off` | 语音息屏 |
| `Do not disturb: on/off` | 勿扰开关 |
| `PcLink: Receiving computer load` | 收到电脑的数据 |
| `PcLink: Microphone over Wi-Fi: on/off` | Wi-Fi 麦克风开关 |
| `UsbMic: Taking the USB connector` | USB 口切到麦克风 |

## 电脑小程序

`scripts/pc_stats/pc_stats.py`，只用 Python 标准库。

- 试跑：`python pc_stats.py --verbose`，几秒内应从 `broadcast` 变成板子的地址。
- 登录自启：`--install`；取消：`--remove`。只写当前用户的启动项，不需要管理员权限。
- 同时只能运行一份，后启动的会直接退出。

局域网协议（UDP，板子监听 18600）：

| 方向 | 内容 |
| --- | --- |
| 电脑到板子 | `xixpc1 <CPU> <内存> <显卡>`，每 2 秒，-1 表示取不到 |
| 电脑到板子 | `xixpc2 <有没有 VB-CABLE，0 或 1> <电脑名>` |
| 电脑到板子 | `xixrec1`，录名字的窗口开着；板子据此走 Wi-Fi 麦克风，并且不理唤醒词 |
| 电脑到板子 | `xixmdl1 offer <字节数> <CRC32>`，有新唤醒词；在板子上点了才会取 |
| 板子到电脑 | `xixmdl1 get <位置>`、`xixmdl1 done`、`xixmdl1 failed` |
| 电脑到板子 | `xixmdl2\0` + 4 字节位置 + 最多 1024 字节内容 |
| 板子到电脑 | `xixdesk1`，应答，电脑收到后不再广播 |
| 板子到电脑 | `xixmic1\0` + 4 字节序号 + 320 个 16 位采样（16 kHz 单声道），都是小端 |

自己训练的唤醒词存在 `assets` 分区最后 128 KB，两个位置轮流写，刷固件和资源包都不会动到。

## 踩过的坑

- 唤醒词「ai li si」在开会时容易误触发，已去掉。门槛 0.05 太松，现在用 0.08。
- 网络协议栈初始化前开 socket 会让板子反复重启（`Invalid mbox`）。
- 识别组件没就绪时服务端会丢掉声音，所以叫醒后的第一句话要靠板子先存着、服务端先排队，两边都要是新版。
