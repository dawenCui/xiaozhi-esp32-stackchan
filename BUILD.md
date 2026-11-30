# 编译本仓库

## 环境

| 项 | 值 |
|---|---|
| ESP-IDF | **v6.0.3**（上游最低要求 v6.0.1，推荐 v6.1；v6.0.3 是本仓库实际验证过的版本） |
| 工具链 | `esp-15.2.0_20251204`（由 `install.sh` 自动装） |
| Python | IDF 自带 venv 即可 |

```sh
source ~/esp/esp-idf-v6.0.3/export.sh
idf.py --version   # 应显示 6.0.3 或更新
```

在脚本 / 非交互 shell 里 `source export.sh` 可能只打印成功却什么都不导出，而且它会按当前 `python3` 去找 venv（机器上是 3.15，就会去找不存在的 `idf6.0_py3.15_env`）。这种情况下显式设变量：

```sh
export IDF_PATH=~/esp/esp-idf-v6.0.3
export IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf6.0_py3.14_env
export PATH="$IDF_PYTHON_ENV_PATH/bin:$IDF_PATH/tools:$PATH"
export ESP_IDF_VERSION=6.0.3
eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
```

`ESP_IDF_VERSION` 不设的话 `idf.py` 会在 `idf_component_manager` 里抛 `TypeError`。另外 `build.py` 用 `.../bin/python3` 配置的缓存，直接跑 `idf.py` 会抱怨解释器不一致 —— 用 `$IDF_PYTHON_ENV_PATH/bin/python3 $IDF_PATH/tools/idf.py …` 调即可。

## 构建（唯一正确入口）

板卡/变体名要用 `manufacturer/type` 形式，不是 `config.json` 里的 `type` 字段：

```sh
python3 scripts/build.py --list-boards          # 查准确名字
python3 scripts/build.py m5stack/core-s3        # 配置 + 编译
```

`scripts/build.py` 是上游的规范入口，它会：

1. 把现有 `sdkconfig` 轮转成 `sdkconfig.old`；
2. 生成 `build/xiaozhi-build.sdkconfig.defaults` 片段（内含 `CONFIG_BOARD_TYPE_M5STACK_CORE_S3=y` 以及 `main/boards/m5stack/core-s3/config.json` 里 `sdkconfig_append` 的那几项）；
3. 用 `-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;<片段>` 调 `idf.py reconfigure`；
4. 编译。

第一次构建会联网拉 `managed_components`（esp-sr、esp_lvgl_port 等），需要网络。

**不要手改 `sdkconfig`。** 这个仓库历史上所有 StackChan 配置都是手改 `sdkconfig` 调出来的，而 `sdkconfig` 是被 gitignore 的生成物 —— 这就是别人 clone 后编不出同样固件的原因。现在 StackChan 的关键配置全部落在 tracked 文件里：

| 配置 | 位置 |
|---|---|
| 板卡身份、相机、GC0308 分辨率 | `main/boards/m5stack/core-s3/config.json` |
| 电台推流用的 WebSocket 服务端（`CONFIG_HTTPD_WS_SUPPORT=y`）、聆听中允许唤醒词打断（`CONFIG_WAKE_WORD_DETECTION_IN_LISTENING=y`） | 同上，`builds[0].sdkconfig_append` |
| 采样率 24000、`AUDIO_INPUT_REFERENCE=false`、I2S/舵机引脚 | `main/boards/m5stack/core-s3/config.h` |
| 语言、唤醒词 | 上游默认（`sdkconfig.defaults.esp32s3` 里 `CONFIG_SR_WN_WN9_NIHAOXIAOZHI_TTS=y`、`CONFIG_LANGUAGE_ZH_CN=y`） |
| 分区表（16MB，assets 在 `0x800000`） | `partitions/v2/16m.csv` |
| NS-Net2 关闭 | `main/audio/engines/afe_audio_engine.cc`（`ns_init = false`，代码级，不是 Kconfig） |

改了上面任何一项之后，`sdkconfig` 不会自动重算 —— **必须删掉 `sdkconfig` 再 `idf.py reconfigure`**（或直接重跑 `scripts/build.py`，它自己会轮转）。留着旧的 `sdkconfig` 继续编译是最容易踩的坑：改看似生效、实际没进固件。

## 烧录

```sh
idf.py -p /dev/cu.usbmodem14101 flash    # 含 0x800000 资源分区，见 docs/stackchan.md
idf.py -p /dev/cu.usbmodem14101 monitor
```

改完代码要回归哪些项，见 [docs/stackchan-tests.md](docs/stackchan-tests.md)（P0 每次必跑，P1 按改动区域选）。

本仓库**不提交任何编译产物**（`.gitignore` 里 `*.bin`、`build/`、`releases/` 都被忽略），所以拿到源码就要自己编译。

如果确实想给别人一个免编译的包，用上游自带的机制发布到 GitHub Releases，别把 bin 提交进树里 —— 提交进去的镜像早晚和源码对不上：

```sh
python3 scripts/build.py m5stack/core-s3 --zip
# 生成 releases/v<版本>_<变体名>.zip，内容是 build/merged-binary.bin
```

注意 `merged-binary.bin` 是整片 16MB 的合并镜像（`write_flash 0x0` 一把梭），会连 NVS 一起覆盖，刷完需要重新配网 —— 和上面按分区刷的行为不同，本项目日常开发不用它。
