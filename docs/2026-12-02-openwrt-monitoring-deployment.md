# OpenWrt 监测脚本修复与真机部署记录

日期：2026-12-02，设备：Kwrt/OpenWrt 24.10.4，`aarch64_cortex-a53`。本记录不含 SSH 地址、账号或配置值。

## 基线与原因

`cnkrouter` 主服务运行 `5a3f1dc` 且联网探测在线；但设备上的 `cnk-blip`、`cnk-cleanup` 哈希与仓库不同。旧 `cnk-blip` 在启动时固定日志文件名，`blips-2026-11-17.log` 一直写到 12 月 2 日，达到约 7.3 MiB；新旧监测日志权限为 `644`。旧 `cnk-cleanup` 仍按天数清理 `/tmp` 顶层的其他文件。仓库版 `cnk-cleanup` 已限制为只清理本程序日志，但此前未安装到设备。今天的主日志还记录一次约 2 秒离线和一次门户重新登录；认证状态机保持不变。

## 验证与部署

| 步骤 | 结果 |
|---|---|
| 隔离回归 | 旧脚本在“跨天”用例失败；修复后 Ubuntu 容器及 OpenWrt 24.10.4 BusyBox 容器通过跨天、未挂载、恢复挂载、权限与单维慢样本测试 |
| 路由器测试 | `make OUT=build-docker test` 全部通过；`sh -n` 与安装清单静态检查通过 |
| SDK 包 | OpenWrt 24.10.4 SDK 产出 `cnkrouter-blip-d3432da.ipk`；无 `PT_INTERP`/`DT_NEEDED`，包清单及权限检查通过。该包仅作为可复现产物，未在设备上执行整包安装 |
| 真机候选测试 | 候选脚本 SHA-256 与本地一致；真机 BusyBox 的隔离回归通过；候选清理脚本 `--dry-run` 通过 |
| 安装 | 备份旧辅助脚本后原子替换 `cnk-blip`、`cnk-cleanup`；仅重启 `cnk-blip`，未重启 `cnkrouter`，未覆盖 UCI |
| 运行验收 | `cnkrouter` 为 running、`--probe` 返回 HTTP 204 在线；监测进程 PID 28657，跨一次 cron 周期仍仅一个进程，心跳持续增长；今天与旧日期监测日志均为 `600` |
| 清理任务 | 原 cron 行的旧参数 `7` 已移除，时间仍为每日 4 点；生效配置的 `log_keep_days=7`，安装后 `--dry-run` 正常且预览删除 0 个文件 |

设备已安装的 `cnk-blip` SHA-256 为 `ce469acd944db251b1aaf63a5a9dd7ee704f77ab3451766c1c24064dab0f5317`，`cnk-cleanup` 为 `2a1341f2b8a47ea7d77c00cfd1aab2d2730d945b046502eff1bcc19e3df599d0`。旧脚本和原 crontab 保存在设备 `/tmp/cnk-monitor-backup-d3432da`，供本次部署后的短期回退，重启后消失。历史日志未删除；旧跨天文件最后写入时间仍为 15:24，权限已收紧到 `600`。

`SLOW_SAMPLE` 只补充采样证据，不等同于确认断网。每秒 ICMP、每 5 秒 DNS 和每 10 秒 HTTP 仍可能漏掉两次采样之间的极短业务卡顿；校园网 AC 的短时异常仍可能出现。
