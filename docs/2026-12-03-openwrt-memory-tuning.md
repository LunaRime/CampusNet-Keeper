# OpenWrt 内存调整记录（2026-12-03）

## 原因与基线

设备物理内存约 405 MiB。调整前 `MemAvailable` 在约 35–75 MiB 间波动；Mihomo RSS 约 96–118 MiB、Go 堆在用约 95 MiB，内核 `SUnreclaim` 约 114–117 MiB。`cnkrouter` RSS 约 0.2 MiB。zram 已使用，未发现 OOM 记录。

Docker 没有运行中或已停止的容器，但 `dockerd`、`containerd` 两个守护进程仍常驻。Mihomo 已使用 `memconservative` Geo 数据加载模式；现有 32 个节点和规则保留。

## 调整

1. 停止并禁用 `/etc/init.d/dockerd`。没有删除镜像、卷或配置；`containerd` 随服务退出。停止后 `MemAvailable` 立即增加约 18 MiB。
2. 在 `/etc/init.d/openclash` 的 `procd_set_param env` 参数中加入 `GOGC=50`，仅降低 Go 垃圾回收的堆增长目标；未修改代理节点、DNS、分流规则或路由器自身直连设置。原脚本备份为 `/etc/init.d/openclash.cnk-pre-gc`，权限 `600`。重启 OpenClash 后确认 Mihomo 进程环境变量为 `GOGC=50`。

## 验证

- OpenClash 与 `cnkrouter` 均为 `running`；路由器直连连通性检查返回 HTTP 204。
- 路由器经代理访问 Google 连通性检查返回 204，GitHub 与 Wikipedia 返回 200；国外域名仍解析为 fake IP。
- 调整后观察到 Mihomo RSS 约 69–82 MiB、`MemAvailable` 约 115–127 MiB、负载低于 0.3，未发现 OOM。与操作前约 65 MiB 可用内存相比，观察期内约增加 50 MiB。内存会随连接与缓存波动，不能以一次采样判定长期上限。

## 恢复与维护

分别恢复 Go GC 设置和 Docker 自动启动：

```sh
cp -p /etc/init.d/openclash.cnk-pre-gc /etc/init.d/openclash
/etc/init.d/openclash restart
/etc/init.d/dockerd enable
/etc/init.d/dockerd start
```

OpenClash 软件包升级可能覆盖对 init 脚本的环境变量修改；升级后应检查 Mihomo 的 `GOGC` 环境。内核未提供 `/proc/slabinfo` 明细，本次没有把约 115 MiB 的不可回收 slab 归因到某一特定子系统，也没有调整内核参数。设备重启后的持续性尚待验证。
