# 与上游的关系

| 项 | 值 |
|---|---|
| 上游仓库 | https://github.com/78/xiaozhi-esp32.git （remote 名 `upstream`） |
| 分叉基点 | 上游 `0d576d3`（2026-10-02，`feat(lilygo): add T-Circle-S3 V1.1 board (#2286)`，v2.5.1 之后） |
| 我们的提交 | 基点之后全部在 `main` 上，线性叠加、中间**没有**夹上游提交。起点 `7923751`（2026-10-05 移植 StackChan 定制功能）。当前数量：`git rev-list --count upstream-main..main` |
| 落后量 | 截至 2026-11-30，`upstream/main` 比我们的基点多 **214 个提交**，并已发布 `v2.5.2`、`v2.6.0` |

## 分支布局

| 分支 | 指向 | 用途 |
|---|---|---|
| `main` | 我们的全部提交 | 默认分支，日常开发 |
| `upstream-main` | 跟踪 `upstream/main` | 看上游进展、merge 前的对照 |
| `port-stackchan` | `0e4e16b` | 早期并行线（保留 NS-Net 的那条），仅作归档 |
| `save/detached-6b2f66e` | `6b2f66e` | 从游离 HEAD 抢救出来的存档 |

标签 `v2.5.0-stackchan-audio-opt` 是我们自己的存档点，不是上游标签。

## 合并上游的做法

```sh
git fetch upstream --tags
git checkout main
git merge upstream/main
```

冲突集中在一个文件：**`main/boards/m5stack/core-s3/m5stack_core_s3.cc`**（我们在这个文件里加了约 2159 行：舵机 worker、avatar、电台联动、PY32/INA226 诊断、头部 MCP），而上游也在改它 —— 例如 `71add187 fix(audio): match CoreS3 duplex I2S frame widths (#2462)` 就动了 CoreS3 音频。

合并后必须做的三件事：

1. `python3 scripts/build.py m5stack/core-s3` 重新配置编译（不要复用旧 `sdkconfig`，原因见 `BUILD.md`）；
2. 烧进真机抓串口，确认 `Servo bus: OK`、idle scan 持续 `wr=(1,1)`、无 `task_wdt`、无 `Ringbuffer of AFE(FEED) is full`；
3. 仓库里不放任何二进制，所以 merge 之后没有"重新打固件包"这一步；如果你对外发过 GitHub Releases 附件，记得同步更新，否则 Release 上的固件和源码不是同一份。

## 有意保留的偏离

这些是主动选择，不是遗漏，merge 时不要被上游"顺手改掉"：

- `ns_init = false`（NS-Net2 关闭）—— 见 `docs/stackchan.md` 的"已知限制"，上游若重新默认启用会直接毁掉识别率。esp-sr 的 `CONFIG_SR_NSN_*` 保持 Kconfig 默认的 `WEBRTC`，不去开 `NSNET2`：代码里 NS 根本没初始化，选了 NSNET2 只会把一个没人用的模型多打进资源分区（约 340 KB）。
- `CONFIG_USE_SERVER_AEC` 保持关闭、`AUDIO_INPUT_REFERENCE=false` —— CoreS3 的 ES7210 没有喇叭回采通道。
- 采样率固定 24000 Hz。
- 电台依赖 esp-http-server 的 WebSocket 服务端，靠 `config.json` 里的 `CONFIG_HTTPD_WS_SUPPORT=y` 打开（上游只有 `otto-robot`、`electron-bot` 这类板子带这一项）。这一项丢了 `main/audio/radio_stream_receiver.cc` 会直接编不过。
- 舵机动作必须走常驻 worker 队列，任何在 esp_timer 回调里做阻塞 UART 的写法都会把 `power_save` / `servo_pose_hold` / 电台重启用定时器一起拖死。
