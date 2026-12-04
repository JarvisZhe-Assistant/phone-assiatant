# BLE 绑定与 ESP-NOW 管理链路实施记录

日期：2026-12-04。状态：第一阶段实现完成，当前 COM3/COM5 双板绑定及管理链路联测通过；电话音频接管不在本阶段验收范围。

## 开发边界

- 小智主机：`D:\work\phone-assiatant`。
- 经典网关：`D:\work\phone-assiatant-gateway`。
- 原 `xiaozhi-realtime`、`Bluetooth-gateway` 只读参考，本轮没有修改。
- 本阶段处理发现、双方按键授权、绑定持久化和 ESP-NOW 认证恢复。来电自动接管小智协议、全双工音频、云端对话留待下一阶段。

## 当前代码

主机的 `main/phone_gateway/` 独立管理 BLE 和 ESP-NOW；应用只负责初始化、显示通知及绑定窗口内的对话输入转交。功能默认存在，没有用户开关。硬件能力符号目前覆盖 ESP32/ESP32-S3；其他芯片保留原应用流程，尚未移植私有 Wi-Fi 队列保护 ABI。

当前实板为 Waveshare ESP32-S3 Touch LCD 3.5B，板级只标记已有对话按钮角色，不修改 GPIO。公共 Button 分发器临时拦截事件，保护单击、双击及按下/松开。其他板型的主对话输入仍需明确标记；应用的 ToggleChatState 回退只拦截语义动作，不能凭它宣称所有板型都支持双击。

经典端删除了正式 UDP socket、mDNS、路由器凭据设置和 AP 关联路径。STA 无线电保留供 ESP-NOW 使用，正常运行不调用 `esp_wifi_connect()`。保留串口、HFP、射频和音频诊断。部分音频帧编解码文件、计数器仍带历史 `udp_` 名称，表示复用的数据格式或诊断字段，不表示还存在 UDP socket。

## 绑定事务与保存

BLE 使用 FFF0/FFF1、协议版本 2、LE Secure Connections 加密。广播仅包含绑定窗口标志和 STA 身份；不含密码、密钥或 IP。Just Works 加密不等于具备密码学层面的 MITM 身份验证，最终授权由两端现场操作完成。

仅在经典端批准当前申请后生成新密钥。双方把候选写入 NVS `gateway_pair2/pending`，结束 BLE 后使用加密 ESP-NOW 和 HMAC 随机挑战验证。认证心跳区分未验证、已准备、已提交；准备要求候选持久化并观察到双向通信。双方验证前不覆盖旧正式绑定；只有收到认证的对端准备状态，才提交 `binding`。只有双方提交状态互相确认，才显示 ready。

验证前失败回退旧绑定；正式提交后保留新绑定继续认证恢复。上电优先恢复未完成的 pending 事务，超时回退。旧配网命名空间暂不迁移为新授权，原路由器凭据不会读取、传送或自动转换为新绑定。首次升级需按新流程重新绑定；清除只针对新命名空间，不删除小智联网配置或手机蓝牙记录。

主机保持 AP 信道，经典端失联后依次寻找信道 1–13，并且只信任已绑定密钥认证的应答。常规恢复不依赖 BLE。绑定正常时停止扫描；离线且应用空闲时每约 12 秒扫描 4 秒。候选选择 30 秒超时，经典绑定窗口 60 秒，ESP-NOW 初次验证 30 秒。

## 串口测试入口

两端 115200 波特率。下列操作进入与物理操作相同的管理队列。

| 命令 | 作用 |
| --- | --- |
| `gateway status` | 查看绑定、pending、ready、阶段、关联状态、信道及内存 |
| `gateway scan` | 主机立即扫描，忙碌时拒绝 |
| `gateway button short` | 主机循环候选；经典端批准当前申请 |
| `gateway button double` | 主机确认当前候选 |
| `gateway provision GW-...` | 主机指定已发现候选，便于诊断 |
| `gateway button long` | 经典端模拟长按 3 秒后松手，开启窗口 |
| `gateway button clear` | 模拟长按 10 秒后松手，清除本机新绑定 |
| `gateway cancel` | 取消未完成申请并恢复旧绑定 |
| `gateway reconnect` | 使用已存身份和密钥重新发起随机挑战 |

经典端 BOOT 按键释放后判定动作，持续按 10 秒不会先开放绑定窗口。RGB 的状态约定见 `gateway-ble-pairing.md`。

经典板 GPIO/RGB 驱动位于 `main/gateway_board.c`，通过可选 hooks 接入管理模块；共享管理代码不包含具体 GPIO。S3 只接入已有对话按钮，不新增物理按键。

## 构建和验收

主机使用 ESP-IDF `fff9895c82d744c7237be8847347bdd1b07c6643`；经典端使用已审核 HFP 接收适配的 `1c8a2feb8132737d08425a00a05b729c861c32e6`。Wi-Fi 二进制 SHA256 保护继续生效，不对未知二进制放行。

主机通过标准 `scripts/build.py waveshare/esp32-s3-touch-lcd-3.5b --name esp32-s3-touch-lcd-3.5b --language zh-CN` 生成配置。使用 Bluedroid BLE 4.2 主机 API，禁用互不兼容的 BLE 5.0 主机 API；已有自定义配置不满足时构建明确报错，需用标准入口重新生成。PSRAM 板启用 SDK 支持的蓝牙外部优先分配；管理队列和媒体队列显式外置，任务栈保持内部。

实机测试前已备份两端 NVS。原始日志、构建日志和备份只保存在各仓库忽略的 `artifacts/pairing-v2/`。`tools/pairing_smoke.py`（网关仓库）可驱动两端串口，验证未授权拒绝、BLE→ESP-NOW 交接和认证恢复；清除操作只影响 v2 绑定，运行前必须已有备份。

最终实机结果见下文。构建、纯协议测试、按键分发测试均不替代无线联测；绑定成功也不代表电话生命周期或 SCO 坏帧率已达标。后续音频验收继续要求实际并发负载 SCO 坏帧严格小于 1%，每次物理媒体测试不超过 5 分钟。

## 本轮失败证据与内存调整

- 初始固件保留正常云连接及 AFE 后，内部 SRAM 空闲约 12 KB、最大块约 2.4 KB。此时尚未完成 BLE 连接，不判定绑定通过。
- 启用 SDK 的 Wi-Fi/lwIP 外部分配和 NVS 外部缓存后，发现 Wi-Fi TX 类型同时变成静态缓冲，默认 16 个内部 DMA 缓冲导致初始化失败：请求 1604 bytes、caps `0x80c`，`ESP_ERR_NO_MEM`。初始化回滚后的空闲值不能代表失败瞬间可用空间。日志：主机 `artifacts/pairing-v2/host-boot-memory-reset.log`。
- 将 PSRAM 主机的静态 TX 默认预算限定为 4 个；当前板 config.json 也明确该值，使用标准构建入口重新生成。不能把需要 DMA 的静态缓冲移入普通 PSRAM；最终余量必须在正常网络、AFE 和 BLE 连接全部运行时测量。
- 实机流程脚本先等待 S3 网络关联，避免启动失败或尚未激活时把 `busy_call` 误判为发现故障。

纯协议测试及真实公共 Button 分发代码测试均通过（各 2 项）。全量主机测试曾运行 178 项，13 项环境错误、56 项跳过：主要是 Windows 临时目录清理/测试 Git 环境、缺少主机 C++ 编译器与 GBK 解码；不能报告为全量通过。单独提供 Zig C++ 和 UTF-8 后 Ogg 测试通过。完整证据位于主机 `artifacts/pairing-v2/host-tests.log`。

## 最终固件与实机结果

- S3：COM3，Waveshare ESP32-S3 Touch LCD 3.5B，身份 `GW-A4CB8FD76EC0`，8 MB PSRAM；保留正常小智联网、云连接、AFE/WakeNet 启动。
- 经典端：COM5，ESP32-D0WD-V3，身份 `GW-582ABDD5C5EC`，8 MB PSRAM 检测、4 MB 映射堆；STA 射频启动但不关联路由器。
- S3 app SHA256：`7aa0e902276c34ba5867bb8509dccfbca2c3923295272ad6f7bb41e7b9aeb765`。
- 经典 app SHA256：`730aadfc1d3f0920de175190d71f9796467d50c98cf987a4529727dab0386c56`。
- 最终烧录日志：主机 `artifacts/pairing-v2/flash-host-deadline.log`，网关 `artifacts/pairing-v2/flash-classic-deadline.log`。两者均完成写入校验及复位，未擦除 NVS。

| 实机项目 | 结果与证据（以下路径在网关仓库） |
| --- | --- |
| 提前单击不能预授权 | 通过，`artifacts/pairing-v2/smoke-final/` |
| 扫描、S3 单击/双击选择、经典端批准 | 通过，BLE 实际加密后才交换密钥；同上 |
| BLE → ESP-NOW 双向认证、双方提交 | 通过，两端 bound/ready=true、pending=false；同上 |
| 已绑定主动重连 | 通过，最终一次 S3 从 recovering 到 ready 约 0.1 秒；同上，仅代表本次暖重连 |
| 两板重启后恢复 | 通过，无需重新 BLE 绑定，正常 AFE 启动后再次检查；`artifacts/pairing-v2/recovery-03/` |
| 关闭并恢复经典端无线电 | 通过；同上 |
| 经典端被强制切到错误信道 | 通过，自动寻找并回到 S3 所在 AP 信道；同上 |
| 经典端单边清除、同 MAC 重新授权换密钥 | 通过；同上 |
| 取消替换绑定 | 通过，旧绑定恢复；同上 |
| 新密钥交接后无线电故障 | 通过，两端约 30 秒超时清除 pending，恢复旧绑定；无线电开启后 ready 恢复；同上 |
| 一分钟以上管理链路观察 | 30 组连续双端状态均 ready，BLE 断开；`artifacts/pairing-v2/steady-final/` |

观察期间最近有效管理包年龄最大为 S3 306 ms、经典端 282 ms。这是状态新鲜度，不是音频单程延迟，也不是丢包率。S3 内部空闲最低 20,031 bytes、最大块 5,632 bytes；经典端内部空闲最低 48,299 bytes、最大块 43,008 bytes。S3 PSRAM 空闲约 5.42 MB，经典端约 3.85 MB。实际 AP 信道为 8，全部稳定样本均为 S3 associated=true、经典端 associated=false。

本轮也修复了回归暴露的两项故障：无线电重开时由唯一 TX 任务重建 ESP-NOW 回调和 peer，关闭前有带截止时间的发送排空确认；候选验证超时检查移到无线电配置之前，配置失败也不能无限挂住事务。信道搜寻在已建立链路收到新 HELLO 时保留短暂等待，避免握手中途换台。故障后的全信道搜寻仍可能约需 16–18 秒，不应等同于暖重连耗时。

内存最终策略：适合的大队列显式分配 PSRAM；SDK 支持的蓝牙、Wi-Fi/lwIP、NVS 缓存外部分配启用；普通 malloc/new 在有 PSRAM 且原门槛更高时采用 256-byte 外部分配门槛。FreeRTOS 栈/内核对象和 DMA 使用其明确的内部能力约束。`gateway status` 增加配对任务栈水位，实测保留约 3.5 KB 以上余量；没有盲目迁移栈。

最终纯协议测试 2 项、Button 分发/非目标芯片空实现测试 2 项通过，12 个共享文件字节一致，新增模块格式检查和 `git diff --check` 通过。最终全量主机套件运行 179 项，11 项错误、60 项跳过（`artifacts/pairing-v2/host-tests-final.log`）：5 项 Windows 临时目录占用清理错误、5 项测试 Git 初始化失败、1 项 Ogg 编译器路径解析失败。Ogg 使用正斜杠编译器路径单独重跑通过（`ogg-tests-final.log`）；全量套件仍不能称为通过。原有 application/板级文件的未修改区域存在历史格式差异，没有做全文件格式化。

## 尚未验证及下一阶段

- 当前只有一对实板。多网关并发、其他 BLE 广播过滤和序号/重放边界有协议测试，但多实板候选选择尚未验证。
- 按键动作通过串口走同一管理队列，公共分发器有真实代码测试；用户手按的手感、RGB 目视颜色、屏幕效果仍待人工确认。其他板型的对话按钮角色标记和硬件兼容性不在当前单板验收结论中。
- 已验证错误信道下自动找回；没有修改用户路由器信道，因此真实 AP 换信道/更换路由器尚未实测。
- 没有执行电话、全双工语音、ASR 或 SCO 坏帧验收；小智协议来电接管和音频桥接是下一阶段。
