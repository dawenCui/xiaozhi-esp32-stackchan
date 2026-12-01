# 静默通知提示（灯 + 铃铛）实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 把"任务完成 → 叫醒云端播报"改成"任务完成 → 琥珀灯 + 状态栏铃铛静默提示；用户问过即灭、30 分钟兜底"，并删除旧主动喊链路。

**Architecture:** Pi bridge 在任务完成时 fire-and-forget `POST http://<设备>:8888/alert`，在 `pi_check_results` 被调用时 `POST /alert/clear`；固件把原 `/notify` 端点替换为这两个无 body、恒 200 的端点，经 `Application::SetNotifyBadge(bool)` 驱动状态栏铃铛（Material Symbols `notifications`）与 12 颗 WS2812 琥珀灯。不做送达确认、不重试排队，兜底是用户主动问。

**Tech Stack:** ESP-IDF v6.0.3 / LVGL（固件）；Python 3 + FastMCP + httpx + pytest（Pi bridge）。

**Spec:** `docs/superpowers/specs/2026-12-01-notify-to-badge-design.md`

## Global Constraints

- 全中文回复；回复用户一律用中文。
- **永远不要删除 `build/` 目录**。
- **绝不切换/重装共享的 `~/esp/esp-idf`，只用 `~/esp/esp-idf-v6.0.3`**。
- **不要相信 `| tail` 的退出码**；判断成败看命令输出内容或 `set -o pipefail`。
- 固件保持 `AUDIO_INPUT_REFERENCE=false`、`CONFIG_USE_SERVER_AEC=n`、24000 Hz 采样率不变。
- **NS-Net2 必须保持关闭（`ns_init=false`）**。
- 所有协议/格式转换在 Pi 侧，ESP32 只解码可播放数据。
- 未经用户批准不得 push/发布到任何外部系统；本计划只做本地 commit。
- **烧录是外部动作，Task 7 开始前必须获得用户明确同意**。
- 固件仓库（`/Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan`）与 Pi 仓库（`/Users/dajun/Git/pi-xiaozhi-mcp`）是两个独立 git repo，commit 分别执行。
- Pi 仓库的 bridge 由用户手动重启，实施者不得代为重启。
- 编译命令（来自 BUILD.md，必须逐字使用非交互 shell 的环境设置）：
  ```sh
  export IDF_PATH=~/esp/esp-idf-v6.0.3
  export IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf6.0_py3.14_env
  export PATH="$IDF_PYTHON_ENV_PATH/bin:$IDF_PATH/tools:$PATH"
  export ESP_IDF_VERSION=6.0.3
  eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
  python3 scripts/build.py m5stack/core-s3
  ```

## 文件结构

| 仓库 | 文件 | 责任 |
|---|---|---|
| Pi | `bridge/server.py` | 通知通道改为 `/alert` 推送；删除 notify 全套 |
| Pi | `bridge/tests/test_alert.py` | 新通道单测（新建） |
| Pi | `bridge/tests/test_notify.py` | 删除（测的行为已移除） |
| Pi | `bridge/tests/conftest.py` | 删除 notify worker 清理逻辑 |
| Pi | `README.md`、`TEST_REPORT.md` | 环境变量与行为描述更新 |
| 固件 | `main/audio/radio_stream_receiver.{h,cc}` | `/notify` → `/alert`、`/alert/clear` 端点 |
| 固件 | `main/application.{h,cc}` | `SetNotifyBadge` + 30 分钟定时器；删 `InjectNotification` |
| 固件 | `main/display/display.h` | `SetNotifyBadge` 虚方法（基类空实现） |
| 固件 | `main/display/lcd_display.{h,cc}` | 状态栏铃铛标签 |
| 固件 | `main/boards/m5stack/core-s3/m5stack_core_s3.cc` | 状态栏强制显示 + LED 琥珀联动 |
| 固件 | `docs/stackchan-tests.md` | 删除 P0-15..18 / N 组；登记 AL 组用例 |

---

### Task 1: Pi bridge 新增静默提示通道（TDD）

**Files:**
- Create: `bridge/tests/test_alert.py`（Pi 仓库）
- Delete: `bridge/tests/test_notify.py`（行为已被替换）
- Modify: `bridge/server.py:99-105`（常量区）、`server.py:341-366`（`_complete_task`）、`server.py:618-628`（`pi_check_results` 入口）、`server.py:1191`（启动日志）

**Interfaces:**
- Produces: `PI_ALERT_URL: str`、`ALERT_TIMEOUT_SECS: int = 3`、`ALERT_ATTEMPTS: int = 2`、`async def _post_alert(path: str) -> bool`、`def _spawn_alert(path: str) -> None`
- 约定：`PI_ALERT_URL` 是设备基础 URL（如 `http://192.168.3.163:8888`），代码拼 `path`。

- [ ] **Step 1: 写失败测试**

新建 `bridge/tests/test_alert.py`（完整内容）：

```python
"""静默提示（/alert、/alert/clear）单测。"""

import pytest

import bridge.server as server


class FakeResponse:
    def __init__(self, status_code=200):
        self.status_code = status_code


class FakeAsyncClient:
    """替身：记录请求 URL，按脚本返回响应或抛异常。"""

    requests = []
    script = []

    def __init__(self, timeout=None):
        self.timeout = timeout

    async def __aenter__(self):
        return self

    async def __aexit__(self, *args):
        return False

    async def post(self, url):
        FakeAsyncClient.requests.append(url)
        action = FakeAsyncClient.script.pop(0)
        if isinstance(action, Exception):
            raise action
        return action


@pytest.fixture(autouse=True)
def _fake_http(monkeypatch):
    FakeAsyncClient.requests = []
    FakeAsyncClient.script = []
    monkeypatch.setattr(server.httpx, "AsyncClient", FakeAsyncClient)
    yield
    FakeAsyncClient.requests = []
    FakeAsyncClient.script = []


@pytest.mark.asyncio
async def test_post_alert_disabled_without_url(monkeypatch):
    monkeypatch.setattr(server, "PI_ALERT_URL", "")
    ok = await server._post_alert("/alert")
    assert ok is False
    assert FakeAsyncClient.requests == []


@pytest.mark.asyncio
async def test_post_alert_sends_to_base_url(monkeypatch):
    monkeypatch.setattr(server, "PI_ALERT_URL", "http://device:8888")
    FakeAsyncClient.script = [FakeResponse(200)]
    ok = await server._post_alert("/alert")
    assert ok is True
    assert FakeAsyncClient.requests == ["http://device:8888/alert"]


@pytest.mark.asyncio
async def test_post_alert_retries_on_network_error(monkeypatch):
    import httpx

    monkeypatch.setattr(server, "PI_ALERT_URL", "http://device:8888")
    FakeAsyncClient.script = [httpx.ConnectError("down"), FakeResponse(200)]
    ok = await server._post_alert("/alert")
    assert ok is True
    assert len(FakeAsyncClient.requests) == 2


@pytest.mark.asyncio
async def test_post_alert_gives_up_after_attempts(monkeypatch):
    import httpx

    monkeypatch.setattr(server, "PI_ALERT_URL", "http://device:8888")
    FakeAsyncClient.script = [httpx.ConnectError("down")] * server.ALERT_ATTEMPTS
    ok = await server._post_alert("/alert")
    assert ok is False
    assert len(FakeAsyncClient.requests) == server.ALERT_ATTEMPTS


@pytest.mark.asyncio
async def test_post_alert_non_200_not_retried(monkeypatch):
    monkeypatch.setattr(server, "PI_ALERT_URL", "http://device:8888")
    FakeAsyncClient.script = [FakeResponse(500)]
    ok = await server._post_alert("/alert")
    assert ok is False
    assert len(FakeAsyncClient.requests) == 1


async def test_complete_task_spawns_alert(monkeypatch, reset_server_state):
    spawned = []
    monkeypatch.setattr(server, "_spawn_alert", lambda path: spawned.append(path))
    server._complete_task("测试任务", True, "[RESULT] 完成")
    assert spawned == ["/alert"]


async def test_complete_task_skips_alert_for_user_stopped(monkeypatch, reset_server_state):
    spawned = []
    monkeypatch.setattr(server, "_spawn_alert", lambda path: spawned.append(path))
    server._complete_task("测试任务", False, "任务已被用户终止")
    assert spawned == []


async def test_check_results_spawns_clear(monkeypatch, reset_server_state):
    spawned = []
    monkeypatch.setattr(server, "_spawn_alert", lambda path: spawned.append(path))
    await server.pi_check_results()
    assert spawned == ["/alert/clear"]
```

- [ ] **Step 2: 运行测试，确认失败**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp && python3 -m pytest bridge/tests/test_alert.py -v
```

Expected: FAIL——`AttributeError: module 'bridge.server' has no attribute '_post_alert'`（或 `_spawn_alert`/`PI_ALERT_URL`）。

- [ ] **Step 3: 实现最小代码**

在 `bridge/server.py` 常量区（第 96-97 行 `PI_NOTIFY_URL` 定义附近）追加：

```python
# 静默提示：任务完成点亮设备铃铛+琥珀灯。填设备基础 URL
# （如 http://192.168.3.163:8888），代码自行拼 /alert 与 /alert/clear；空=关闭。
PI_ALERT_URL = os.environ.get("PI_ALERT_URL", "")
ALERT_TIMEOUT_SECS = 3   # 单次请求超时
ALERT_ATTEMPTS = 2       # 网络错误最多尝试次数（尽力而为，不做长重试）
```

在 `_complete_task` 函数定义之前（约第 341 行）插入：

```python
async def _post_alert(path: str) -> bool:
    """尽力而为地发一次视觉提示；任何失败只记日志，不抛出。"""
    if not PI_ALERT_URL:
        return False
    url = PI_ALERT_URL.rstrip("/") + path
    for attempt in range(1, ALERT_ATTEMPTS + 1):
        try:
            async with httpx.AsyncClient(timeout=ALERT_TIMEOUT_SECS) as client:
                resp = await client.post(url)
            if resp.status_code == 200:
                logger.info("alert 已发送: %s", path)
                return True
            logger.warning("alert 非 200 (%d): %s", resp.status_code, path)
            return False
        except Exception as e:
            logger.warning("alert 第 %d/%d 次失败: %s: %s",
                           attempt, ALERT_ATTEMPTS, type(e).__name__, e)
    return False


def _spawn_alert(path: str) -> None:
    """fire-and-forget：不阻塞任务收尾/工具响应。"""
    if not PI_ALERT_URL:
        return
    asyncio.create_task(_post_alert(path))
```

修改 `_complete_task` 尾部（原第 363-365 行）：

```python
    # 用户 pi_stop 主动终止的任务不提示（用户自己停的，不打扰）。
    if not (not ok and output == "任务已被用户终止"):
        _spawn_alert("/alert")
```

修改 `pi_check_results` 入口（原第 627-628 行前后），加一行：

```python
    # 用户问过 = 看过：熄灭设备提示（不阻塞工具响应）。
    _spawn_alert("/alert/clear")
```

修改启动日志（原第 1191 行）：

```python
    logger.info("  PI_ALERT_URL=%s", PI_ALERT_URL or "(disabled)")
```

- [ ] **Step 4: 运行新测试，确认通过**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp && python3 -m pytest bridge/tests/test_alert.py -v
```

Expected: 8 passed。

- [ ] **Step 5: 删除旧 notify 测试文件**

```sh
rm /Users/dajun/Git/pi-xiaozhi-mcp/bridge/tests/test_notify.py
```

原因：`test_complete_task_enqueues_notify` 等用例测的行为已被 `/alert` 取代；其余用例测的函数将在 Task 2 删除。

- [ ] **Step 6: 跑全量测试**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp && python3 -m pytest bridge/tests/ -v
```

Expected: 全部 PASS（原 80 个用例中 test_notify.py 的 14 个被删除，新增 8 个）。

- [ ] **Step 7: 提交**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp
git add bridge/server.py bridge/tests/test_alert.py bridge/tests/test_notify.py
git commit -m "feat(bridge): 通知改为静默提示 /alert，替换主动喊链路"
```

---

### Task 2: Pi bridge 删除旧 notify 实现与文档

**Files:**
- Modify: `bridge/server.py`（删除常量、函数、globals、seq）
- Modify: `bridge/tests/conftest.py:41-45`
- Modify: `README.md:196,205`（行号以实际为准）
- Modify: `TEST_REPORT.md`（notify 相关行）

**Interfaces:**
- Consumes: Task 1 已把行为切换到 `/alert`；本任务只删死代码，不改行为。
- 删除后不得存在任何 `NOTIFY_` / `_notify` / `PI_NOTIFY_URL` / `_results_check_seq` 引用。

- [ ] **Step 1: 删除 server.py 中的旧通知代码**

删除以下内容（均在 `bridge/server.py`）：

1. 常量：`NOTIFY_TIMEOUT_SECS`、`NOTIFY_TRIGGER_MAX_BYTES`、`NOTIFY_MAX_ATTEMPTS`、`NOTIFY_BUSY_MAX_ATTEMPTS`、`NOTIFY_RETRY_DELAY_SECS`、`NOTIFY_CONFIRM_TIMEOUT_SECS`、`NOTIFY_CONFIRM_ATTEMPTS`、`PI_NOTIFY_URL`（含注释）。
2. 文件头注释中 `PI_NOTIFY_URL — 后台任务完成推送到设备的 URL` 一行，改为 `PI_ALERT_URL — 设备基础 URL（静默提示 /alert /alert/clear；默认空=关闭）`。
3. globals：`_notify_queue`、`_notify_worker_task`、`_results_check_seq`（及注释）。
4. 函数：`_build_notify_text`、`_wait_for_results_check`、`_deliver_notify`、`_notify_worker`、`_get_notify_queue`、`_ensure_notify_worker`、`_enqueue_notify`、`_stop_radio_push_after_notify`。
5. `pi_check_results` 内的 `_results_check_seq += 1` 与 `global _results_check_seq` 两行。

- [ ] **Step 2: 修改 conftest.py**

`bridge/tests/conftest.py` 的 `reset_server_state` fixture 中删除以下 5 行：

```python
    worker = getattr(server, "_notify_worker_task", None)
    if worker is not None and not worker.done():
        worker.cancel()
    server._notify_worker_task = None
    server._notify_queue = None
```

（保留 fixture 其余逻辑；以实际代码块为准，删除所有对 `_notify_worker_task` / `_notify_queue` 的引用。）

- [ ] **Step 3: 验证无残留**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp && grep -rn "NOTIFY_\|_notify\|PI_NOTIFY_URL\|_results_check_seq" bridge/ README.md TEST_REPORT.md
```

Expected: 仅 README.md 修改前的旧描述若尚未更新会命中——继续 Step 4 更新文档；`bridge/` 下应无命中。

- [ ] **Step 4: 更新 README.md 与 TEST_REPORT.md**

`README.md` 环境变量表（原第 196 行）：

```markdown
| `PI_ALERT_URL` | 否 | 设备基础 URL（如 `http://192.168.3.163:8888`）；默认空 = 关闭静默提示 |
```

`README.md` 限制一节（原第 205 行）整段替换为：

```markdown
- **静默提示需配置** —— 配置 `PI_ALERT_URL` 且固件实现了 `/alert` 端点后，后台任务完成时设备亮琥珀灯 + 状态栏铃铛，不会出声；用户问"结果呢"时云端调 `pi_check_results`，设备提示同步熄灭（30 分钟未问自动熄灭）。推送是尽力而为：设备离线只记日志，不重试排队；结果始终可通过 `pi_check_results` 取回
```

`TEST_REPORT.md` 中删除所有通知推送相关条目（搜索 `notify`、`NOTIFY`、`409`、`90 秒`、`触发语` 定位）。

- [ ] **Step 5: 全量测试**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp && python3 -m pytest bridge/tests/ -v
```

Expected: 全部 PASS。

- [ ] **Step 6: 提交**

```sh
cd /Users/dajun/Git/pi-xiaozhi-mcp
git add bridge/server.py bridge/tests/conftest.py README.md TEST_REPORT.md
git commit -m "chore(bridge): 删除主动喊链路残留（确认/重试/409 预算/触发语）"
```

---

### Task 3: 固件回归用例先行（stackchan-tests.md）

**Files:**
- Modify: `docs/stackchan-tests.md`（本仓库）

**Interfaces:**
- 后续 Task 4-6 的实现以本任务登记的 AL 用例为验收标准。

- [ ] **Step 1: 删除旧 notify 用例与需求条目**

在 `docs/stackchan-tests.md` 中：

1. 删除 P0 表中的 P0-15、P0-16、P0-17、P0-18 四行（原第 98-101 行）。
2. 删除整个「N 组：通知注入」节（原第 158-168 行，含总规则与 N1-N5 表格）。
3. 删除第 5 节需求登记表中「后台任务完成通知注入：非 Speaking 必达、Speaking 409、电台可打断」一行（原第 205 行）。
4. 第 6 节中「通知注入后云端偶发不回话」整段（原第 214 行）删除——该现象随主动喊链路一并移除。

- [ ] **Step 2: 新增 AL 组用例**

在已删除的 N 组位置插入：

```markdown
### AL 组：静默通知提示（改 `/alert`、`SetNotifyBadge` 路径时）

**总规则（2026-12-01 定）**：任务完成只做视觉提示（琥珀灯 + 状态栏铃铛），不注入对话、不打断任何声音；用户问过结果（云端调 `pi_check_results`）后提示立即熄灭，否则 30 分钟兜底自动熄灭。

| 编号 | 名称 | 步骤 | 判定 |
|---|---|---|---|
| AL-1 | 点亮 | 待机时 `curl -X POST http://<设备IP>:8888/alert` | 200；日志 `NotifyBadge on`；状态栏右侧出现琥珀色铃铛（人工确认）；灯变琥珀色（人工确认） |
| AL-2 | 熄灭 | `curl -X POST http://<设备IP>:8888/alert/clear` | 200；日志 `NotifyBadge off`；铃铛消失、灯恢复当前情绪色 |
| AL-3 | 30 分钟兜底 | 点亮后不询问，等待 30 分钟（或临时把超时常量改 5s 重编验证一次后改回） | 日志 `NotifyBadge off`；铃铛消失 |
| AL-4 | 联调点亮 | 设备侧配置 `PI_ALERT_URL=http://<设备IP>:8888` 重启 bridge；跑一个后台任务 | bridge 日志 `alert 已发送: /alert`；设备铃铛亮起 |
| AL-5 | 问过即灭 | 对上一步结果说"任务完成了吗"触发 `pi_check_results` | bridge 日志 `alert 已发送: /alert/clear`；设备铃铛熄灭 |
| AL-6 | 不打断 | 电台播放中 / 对话中 `curl -X POST http://<设备IP>:8888/alert` | 200；日志无 `Radio playing interrupted`、无会话关闭/状态切换；声音不中断 |
```

- [ ] **Step 3: 第 5 节登记新需求**

在需求登记表末尾追加：

```markdown
| 静默通知提示：任务完成只亮琥珀灯+状态栏铃铛，不注入对话；问过即灭、30 分钟兜底（`POST /alert`、`POST /alert/clear` → `SetNotifyBadge`） | `<Task 4 提交后补哈希>` | AL-1、AL-2、AL-3、AL-4、AL-5、AL-6 |
```

- [ ] **Step 4: 提交**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
git add docs/stackchan-tests.md
git commit -m "docs: 登记静默通知提示需求与 AL 回归用例，移除 notify 注入用例"
```

---

### Task 4: 固件端点替换 + Application 状态

**Files:**
- Modify: `main/audio/radio_stream_receiver.h:51-56`
- Modify: `main/audio/radio_stream_receiver.cc:18-19,42,64-70,174-214`
- Modify: `main/application.h:115-117,159`
- Modify: `main/application.cc`（构造函数 esp_timer 块 ~37-54、析构、`OnStateChanged` idle 分支 1021-1026、`InjectNotification` 1326-1362）
- Modify: `main/display/display.h`（`SetEmotion` 声明附近）

**Interfaces:**
- Produces: `void Application::SetNotifyBadge(bool on)`；`Display::SetNotifyBadge(bool on)`（基类空实现在本任务落地，LcdDisplay/板级实现在 Task 5/6）。
- Consumes: Task 5/6 依赖这里的 `SetNotifyBadge` 调用链与端口名 `/alert`、`/alert/clear`。

- [ ] **Step 1: 修改 radio_stream_receiver.h**

删除第 51-52 行的 `NotifyHandler` 声明及注释，替换为：

```cpp
    // POST /alert：任务完成静默提示点亮；POST /alert/clear：用户问过熄灭
    static esp_err_t AlertOnHandler(httpd_req_t* req);
    static esp_err_t AlertClearHandler(httpd_req_t* req);
```

删除 `esp_err_t HandleNotify(httpd_req_t* req);`（第 56 行）。

- [ ] **Step 2: 修改 radio_stream_receiver.cc**

1. 删除第 18-19 行 `kNotifyMaxBodyBytes` 常量。
2. 第 42 行 `config.max_uri_handlers = 2;` 改为 `config.max_uri_handlers = 3;`。
3. 第 64-70 行的 `notify_uri` 注册块整体替换为：

```cpp
    httpd_uri_t alert_uri = {
        .uri = "/alert",
        .method = HTTP_POST,
        .handler = AlertOnHandler,
        .user_ctx = this,
    };
    httpd_register_uri_handler(server_, &alert_uri);

    httpd_uri_t alert_clear_uri = {
        .uri = "/alert/clear",
        .method = HTTP_POST,
        .handler = AlertClearHandler,
        .user_ctx = this,
    };
    httpd_register_uri_handler(server_, &alert_clear_uri);
```

4. 删除 `NotifyHandler`（174-179 行）与 `HandleNotify`（181-214 行）两个函数，替换为：

```cpp
esp_err_t RadioStreamReceiver::AlertOnHandler(httpd_req_t* req) {
    Application::GetInstance().SetNotifyBadge(true);
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}

esp_err_t RadioStreamReceiver::AlertClearHandler(httpd_req_t* req) {
    Application::GetInstance().SetNotifyBadge(false);
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}
```

- [ ] **Step 3: 修改 display.h**

在 `SetEmotion` 虚方法声明之后加：

```cpp
    // 任务完成静默提示：状态栏铃铛/灯光联动（基类空实现）
    virtual void SetNotifyBadge(bool on) {}
```

- [ ] **Step 4: 修改 application.h**

1. 删除第 115-117 行的 `InjectNotification` 注释与声明。
2. 在第 114 行 `SendUserText` 声明后加：

```cpp
    // 静默提示：点亮/熄灭状态栏铃铛与通知灯；on=true 重置 30 分钟兜底超时。
    void SetNotifyBadge(bool on);
```

3. 删除第 159 行 `std::string pending_notification_text_;`。
4. 私有成员区（`clock_timer_handle_` 附近）加：

```cpp
    esp_timer_handle_t notify_badge_timer_ = nullptr;
    bool notify_badge_on_ = false;
    static void NotifyBadgeTimeoutCallback(void* arg);
```

- [ ] **Step 5: 修改 application.cc**

1. 构造函数中参照 clock timer（第 37-47 行）创建通知定时器，在 `esp_timer_start_periodic(clock_timer_handle_, 1000000);`（第 102 行）之后加：

```cpp
    esp_timer_create_args_t badge_timer_args = {
        .callback = NotifyBadgeTimeoutCallback,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "notify_badge",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&badge_timer_args, &notify_badge_timer_);
```

2. 析构函数中 clock timer 清理块（第 52-54 行）之后加：

```cpp
    if (notify_badge_timer_ != nullptr) {
        esp_timer_stop(notify_badge_timer_);
        esp_timer_delete(notify_badge_timer_);
    }
```

3. `OnStateChanged` 的 idle 分支删除第 1021-1026 行的 `pending_notification_text_` 消费块（三行注释 + if 块）。
4. 删除整个 `InjectNotification` 实现（1326-1362 行）。
5. 在 `SendUserText` 实现之后加：

```cpp
void Application::SetNotifyBadge(bool on) {
    Schedule([this, on]() {
        notify_badge_on_ = on;
        if (auto display = Board::GetInstance().GetDisplay()) {
            display->SetNotifyBadge(on);
        }
        if (notify_badge_timer_ != nullptr) {
            esp_timer_stop(notify_badge_timer_);
            if (on) {
                // 兜底：30 分钟无人询问自动熄灭
                esp_timer_start_once(notify_badge_timer_, 30ULL * 60 * 1000000);
            }
        }
        ESP_LOGI(TAG, "NotifyBadge %s", on ? "on" : "off");
    });
}

void Application::NotifyBadgeTimeoutCallback(void* arg) {
    auto* app = static_cast<Application*>(arg);
    app->SetNotifyBadge(false);
}
```

- [ ] **Step 6: 编译验证**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
export IDF_PATH=~/esp/esp-idf-v6.0.3
export IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf6.0_py3.14_env
export PATH="$IDF_PYTHON_ENV_PATH/bin:$IDF_PATH/tools:$PATH"
export ESP_IDF_VERSION=6.0.3
eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
python3 scripts/build.py m5stack/core-s3
```

Expected: 编译成功（`Project build complete`）。若应用层出现未使用变量告警之外的新错误，逐一修复。

- [ ] **Step 7: 把提交哈希补进 docs/stackchan-tests.md 第 5 节**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
# 先提交代码，拿到哈希
git add main/audio/radio_stream_receiver.h main/audio/radio_stream_receiver.cc main/application.h main/application.cc main/display/display.h
git commit -m "feat(firmware): /notify 替换为 /alert 与 /alert/clear，新增 SetNotifyBadge"
git log -1 --format=%h
```

把输出的哈希替换 `docs/stackchan-tests.md` 中的 `<Task 4 提交后补哈希>`，然后：

```sh
git add docs/stackchan-tests.md
git commit -m "docs: 补记静默提示需求的引入提交"
```

---

### Task 5: 固件铃铛 UI（lcd_display）

**Files:**
- Modify: `main/display/lcd_display.h:14-34`（成员区）、`lcd_display.h:47`（虚方法区）
- Modify: `main/display/lcd_display.cc:476-482`（status_bar_ 与 notification_label_ 创建处）、文件尾部（SetNotifyBadge 实现，`SetEmotion` 实现 `lcd_display.cc:1132` 附近）

**Interfaces:**
- Consumes: `Display::SetNotifyBadge(bool)`（Task 4）。
- Produces: `LcdDisplay::SetNotifyBadge` 实现，供 Task 6 的 `M5StackAvatarDisplay` 通过 `SpiLcdDisplay::SetNotifyBadge` 复用。

- [ ] **Step 1: 修改 lcd_display.h**

成员区（`emoji_box_` 声明附近）加：

```cpp
    lv_obj_t* bell_label_ = nullptr;
```

public 虚方法区（`SetEmotion` 声明附近）加：

```cpp
    virtual void SetNotifyBadge(bool on) override;
```

- [ ] **Step 2: 修改 lcd_display.cc**

1. 第 477 行 `lv_obj_set_width(notification_label_, LV_HOR_RES * 0.8);` 改为 `LV_HOR_RES * 0.7`（给右侧铃铛让位）。
2. 在 `notification_label_` 创建块（476-482 行）之后插入：

```cpp
    bell_label_ = lv_label_create(status_bar_);
    lv_label_set_text(bell_label_, MATERIAL_SYMBOLS_NOTIFICATIONS);
    lv_obj_set_style_text_font(bell_label_, icon_font, 0);
    lv_obj_set_style_text_color(bell_label_, lv_color_hex(0xFFB400), 0);
    lv_obj_align(bell_label_, LV_ALIGN_TOP_RIGHT, -lvgl_theme->spacing(2), 0);
    lv_obj_add_flag(bell_label_, LV_OBJ_FLAG_HIDDEN);
```

3. 在 `LcdDisplay::SetEmotion` 实现（1132 行）之前加：

```cpp
void LcdDisplay::SetNotifyBadge(bool on) {
    DisplayLockGuard lock(this);
    if (bell_label_ == nullptr) {
        return;
    }
    if (on) {
        lv_obj_remove_flag(bell_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(bell_label_, LV_OBJ_FLAG_HIDDEN);
    }
}
```

- [ ] **Step 3: 编译验证**

使用与 Task 4 Step 6 相同的环境与命令：

```sh
python3 scripts/build.py m5stack/core-s3
```

Expected: 编译成功。

- [ ] **Step 4: 提交**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
git add main/display/lcd_display.h main/display/lcd_display.cc
git commit -m "feat(display): 状态栏琥珀色铃铛通知徽标"
```

---

### Task 6: 固件板级联动（状态栏强制显示 + 琥珀灯）

**Files:**
- Modify: `main/boards/m5stack/core-s3/m5stack_core_s3.cc`
  - `M5StackAvatarDisplay` 类（1162-1321 行）：成员、`SetNotifyUpdater`、`SetNotifyBadge` override、`RefreshBarsLocked`
  - 板级初始化（2369-2371 行 `SetLedUpdater` 注册处）：注册通知回调
  - `UpdateLedsFromEmotion`（1709-1734 行）：记录 `last_emotion_`、尊重 `led_notify_`
  - `RegisterLedMcpTools`（1830-1869 行）：手动设色时清除 `led_notify_`
  - 板级成员（`led_manual_` 附近，1441 行）：`led_notify_`、`last_emotion_`

**Interfaces:**
- Consumes: `SpiLcdDisplay::SetNotifyBadge(bool)`（Task 5）、`Rgb888To565` / `Py32SetLedFrame`（现有）。
- Produces: 板级行为——badge on 强制显示 status_bar、灯琥珀；off 恢复。

- [ ] **Step 1: 修改 M5StackAvatarDisplay 类**

1. 在 `SetLedUpdater`（1162 行）之后加：

```cpp
    void SetNotifyUpdater(std::function<void(bool)> fn) { notify_updater_ = std::move(fn); }

    void SetNotifyBadge(bool on) override {
        SpiLcdDisplay::SetNotifyBadge(on);
        DisplayLockGuard lock(this);
        notify_badge_ = on;
        RefreshBarsLocked();
        if (notify_updater_) notify_updater_(on);
    }
```

2. 重构 `SetActiveLocked`（1267-1277 行）：

```cpp
    void SetActiveLocked(bool active) {
        if (active == active_mode_) return;
        active_mode_ = active;
        RefreshBarsLocked();
    }

    void RefreshBarsLocked() {
        if (top_bar_) {
            if (active_mode_) {
                lv_obj_remove_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (status_bar_) {
            if (active_mode_ || notify_badge_) {
                lv_obj_remove_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
```

3. `TryInitAvatar`（1297-1320 行）中把以下三行：

```cpp
        if (top_bar_)    lv_obj_add_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
        if (status_bar_) lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
```

替换为：

```cpp
        RefreshBarsLocked();
```

4. 成员区（1250-1259 行）加：

```cpp
    std::function<void(bool)> notify_updater_;
    bool notify_badge_ = false;
```

- [ ] **Step 2: 板级注册通知灯回调**

在 2369-2371 行 `SetLedUpdater` 注册块之后加：

```cpp
        avatar_display->SetNotifyUpdater([this](bool on) {
            if (on) {
                uint16_t amber = Rgb888To565(255, 180, 0);
                uint16_t colors[12];
                for (int i = 0; i < 12; i++) colors[i] = amber;
                Py32SetLedFrame(colors, 12);
                led_notify_ = true;
            } else if (led_notify_) {
                led_notify_ = false;
                UpdateLedsFromEmotion(last_emotion_.c_str());
            }
        });
```

- [ ] **Step 3: LED 状态规则**

1. 板级成员（1441 行 `led_manual_` 附近）加：

```cpp
    bool led_notify_ = false;
    std::string last_emotion_;
```

2. `UpdateLedsFromEmotion`（1709 行）开头：

```cpp
    void UpdateLedsFromEmotion(const char* emotion) {
        if (!py32_dev_) return;
        last_emotion_ = emotion ? emotion : "";
        if (led_manual_ || led_notify_) return;
```

（原第二行 `if (led_manual_) return;` 被上面的语句替换。）

3. `RegisterLedMcpTools` 中 `self.led.set_color` 与 `self.led.turn_off` 的 `led_manual_ = true;` 之后各加一行：

```cpp
                led_notify_ = false;  // 用户手动设色，接管通知灯
```

（`self.led.auto` 的 `led_manual_ = false;` 不需要改。）

- [ ] **Step 4: 编译验证**

```sh
python3 scripts/build.py m5stack/core-s3
```

Expected: 编译成功。

- [ ] **Step 5: 提交**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
git add main/boards/m5stack/core-s3/m5stack_core_s3.cc
git commit -m "feat(core-s3): 通知徽标强制显示状态栏并联动琥珀灯"
```

---

### Task 7: 烧录与上机回归（需用户明确同意后开始）

**Files:** 无代码改动；执行回归。

**Interfaces:**
- Consumes: Task 1-6 的全部产物。

**开始前检查清单：**
- [ ] 已获得用户对烧录的明确同意。
- [ ] 确认当前串口设备名（`ls /dev/cu.usbmodem*`）与设备 IP（串口日志 `sta ip:`）。
- [ ] bridge 环境已配置 `PI_ALERT_URL=http://<设备IP>:8888`，且由用户手动重启（实施者不得代重启）。

- [ ] **Step 1: 烧录**

```sh
cd /Users/dajun/Git/stackchan/StackChan/xiaozhi-esp32-stackchan
export IDF_PATH=~/esp/esp-idf-v6.0.3
export IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf6.0_py3.14_env
export PATH="$IDF_PYTHON_ENV_PATH/bin:$IDF_PATH/tools:$PATH"
export ESP_IDF_VERSION=6.0.3
eval "$($IDF_PYTHON_ENV_PATH/bin/python $IDF_PATH/tools/idf_tools.py export)"
$IDF_PYTHON_ENV_PATH/bin/python3 $IDF_PATH/tools/idf.py -p /dev/cu.usbmodem14201 flash
```

（串口名以 Step 0 检查结果为准。）

- [ ] **Step 2: AL-1 点亮**

待机状态下：

```sh
curl -s -o /dev/null -w "%{http_code}\n" -X POST http://<设备IP>:8888/alert
```

Expected: `200`；串口出现 `NotifyBadge on`；状态栏右侧出现琥珀色铃铛、灯变琥珀（人工确认，截图留证）。

- [ ] **Step 3: AL-2 熄灭**

```sh
curl -s -o /dev/null -w "%{http_code}\n" -X POST http://<设备IP>:8888/alert/clear
```

Expected: `200`；串口 `NotifyBadge off`；铃铛消失、灯恢复情绪色。

- [ ] **Step 4: AL-6 不打断**

1. 电台播放中（Pi 侧推流）执行 `/alert` 与 `/alert/clear`：Expected 200，串口无 `Radio playing interrupted`、无状态切换。
2. 对话中（唤醒后 `listening`/`speaking`）执行 `/alert`：Expected 200，日志无 `Closing audio channel`，声音不中断。

- [ ] **Step 5: AL-4 / AL-5 联调**

1. 让 Pai 跑一个后台任务，完成后：bridge 日志出现 `alert 已发送: /alert`；设备铃铛亮起。
2. 对设备说"任务完成了吗"：bridge 日志出现 `alert 已发送: /alert/clear`；设备铃铛熄灭、灯恢复。

- [ ] **Step 6: AL-3 超时兜底**

版本 A（推荐，需再烧录一次）：把 `application.cc` 中 `30ULL * 60 * 1000000` 临时改为 `5ULL * 1000000`，重编烧录验证 5 秒后 `NotifyBadge off`，然后改回并重编烧录正式版。
版本 B：点亮后等待 30 分钟人工确认。

- [ ] **Step 7: P0 全量回归**

按 `docs/stackchan-tests.md` 跑 P0 全部条目（P0-15..18 已删除），逐条贴证据。报告区分"机器已判定"与"需要人配合"。

- [ ] **Step 8: 结果报告**

输出：每条 AL 用例的判定证据（HTTP 码、串口日志原文、bridge 日志原文）、P0 结果、未覆盖项（如超时未跑到则说明）。

---

## Self-Review 记录

- **Spec 覆盖**：视觉形态（Task 5/6）、消除条件（Task 4/1）、旧链路删除（Task 2/4）、文档回归（Task 2/3）、测试（Task 1/7）均有对应任务。
- **类型一致性**：`SetNotifyBadge(bool)`、`SetNotifyUpdater(std::function<void(bool)>)`、`_post_alert(str)->bool`、`_spawn_alert(str)->None` 在全部任务中签名一致。
- **占位符**：唯一占位符为 Task 3 的 `<Task 4 提交后补哈希>`，Task 4 Step 7 有明确填补步骤。
- **已知取舍**：固件无 host 单测框架，Task 4-6 以编译 + Task 7 上机用例作为验证；AL-3 超时用例需要额外烧录或人工等待。
