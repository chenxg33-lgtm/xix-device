# 训练唤醒词

桌面副屏用一个约 40 KB 的小网络认「艾瑞斯」，不用 MultiNet。这里是在电脑上用自己和家人的声音微调它的程序。

## 怎么用

双击桌面的「训练唤醒词」，浏览器会打开一个只有这台电脑能访问的页面。

1. **录音**：填名字，点「开始录音」，在板子的「电脑」里打开麦克风，看到变绿就念。没录好会自动重来。
2. **训练**：点「开始训练」，用所有人的录音一起训练。
3. **装到板子**：点「装到板子」，再到板子的「设置」里滑到唤醒词那页点一下。想退回上一个，在同一页点两下。

- 录音窗口开着时，板子不理唤醒词，麦克风走 Wi-Fi，因为 Windows 会改变 USB 麦克风的声音。
- 录音和训练结果只在 `%LOCALAPPDATA%\IrisWakeWord`。录音是个人信息，本人愿意才录，页面上能按人删掉；删掉后要重新训练，旧结果里才没有这份声音。
- 关掉网页约三分钟后程序自己退出，正在训练时会等训练完。
- 要先装好并运行 `scripts/pc_stats`，它负责和板子通信。

## 打包

在 Windows 上：

```powershell
python -m venv .venv
.venv\Scripts\pip install -r scripts\wake_word\requirements.txt
.venv\Scripts\python scripts\wake_word\package.py C:\somewhere --icon
```

得到的文件夹自带 Python，删掉文件夹和图标就是卸载。

## 文件

| 文件 | 内容 |
| --- | --- |
| `app.py`、`page.html` | 本机网页和它背后的操作 |
| `session.py` | 引导录音，判断录得好不好 |
| `tune.py` | 微调最后两层，并用没参加训练的录音打分 |
| `features.py`、`model.py` | 和固件里 `main/audio/wake_words/wake_net.cc` 算法一致，改一边必须改另一边，测试会比对 |
| `board.py` | 经 `pc_stats` 收声音、发模型 |
| `base.xwn`、`base.npz` | 底子网络，和它在合成语音、普通说话上的中间结果 |

固件自带的网络是 `main/boards/waveshare/esp32-s3-touch-lcd-1.85c/wake_word.xwn`，和 `base.xwn` 相同。

## 底子是怎么来的

- 「艾瑞斯」和相近的词：两个开源中文语音模型（Kokoro v1.1、AISHELL-3 VITS）的 274 种合成声音。
- 普通说话：FLEURS 普通话（CC BY 4.0）。
- 每段随机改快慢（名字从 0.36 到 1.1 秒）和音高，吞掉一点尾音，加混响、噪声、音量变化；另有敲击、风声、哨音等大量没有人声的反例。六分之一的声音不参加训练，只用来打分。
- 网络：每 20 毫秒 40 个频带减去背景，一层卷积，四组逐通道加逐点卷积，约 3.5 万个参数，每 40 毫秒出一次分。

测试：`python -m pytest scripts/tests/test_wake_word.py scripts/tests/test_pc_stats.py`（要 numpy 和 C++ 编译器）。
