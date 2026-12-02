# OpenClash 路由器代理部署记录（2026-12-02）

## 运行状态

- 设备：OpenWrt 24.10.4，aarch64；OpenClash 0.47.024-r29。
- 核心：Mihomo v1.19.34，安装于 `/etc/openclash/core/clash_meta`。下载压缩包的 SHA-256 与官方发布值 `daaf78a6240a282cdfd75bcbf98fe321f6bd52765cc29e79f344191198f0b50f` 一致。
- 配置：`/etc/openclash/config/campus-lan.yaml`，由本机 Clash Verge 的现有缓存生成，包含 32 个节点、3 个策略组。OpenClash 运行文件为 `/etc/openclash/campus-lan.yaml`。两份配置权限均为 `600`。
- OpenClash 已启用。私有地址、校园教育域名和中国大陆流量直连，其余流量使用自动选择组；路由器自身不走代理，IPv6 代理关闭，LAN 的 TCP/UDP 透明转发及 fake-IP DNS 已启用。
- 校园网认证服务 `cnkrouter` 保持运行。代理订阅站点在部署时发生 TLS 中断，因此本次使用缓存，未设置自动更新。订阅恢复后应更新缓存并重新生成配置。

## 验证证据

- Mihomo 配置校验通过；OpenClash 转换后的运行配置有 32 个节点、3 个组、524 条规则，代理、DNS 和控制端口均监听。
- 从路由器经代理访问 Google 连通性检查返回 `204`，GitHub 和 Wikipedia 返回 `200`。
- 路由器 DNS 对国外域名返回 `198.18.0.0/16` fake IP；nftables 中 OpenClash 转发规则有非零计数，日志记录到局域网客户端的分流请求。
- 路由器直连的校园网连通性检查返回 `204`，`cnkrouter` 为 `running`；代理运行时 `MemAvailable` 约 98–115 MB。
- 控制 API 未授权请求返回 `401`。路由器原有显式代理认证仍启用，未带账号的 HTTP 代理请求返回 `407`；透明转发不需要客户端填写该账号。
- 自动回滚期限过后，OpenClash 仍为启用状态，Mihomo 核心和 `cnkrouter` 均在运行。

## 维护与回滚

- 原 OpenClash UCI 配置备份：`/etc/config/openclash.cnk-preproxy`，权限 `600`。配置文件和备份都含私有信息，不应提交到 Git。
- 如需恢复部署前状态，在路由器上执行：

  ```sh
  /etc/init.d/openclash stop
  cp /etc/config/openclash.cnk-preproxy /etc/config/openclash
  /etc/init.d/openclash disable
  /etc/init.d/dnsmasq restart
  ```

- OpenClash 旧版曾在首次启动时误走“快速启动”，只生成一个端口配置。清除 `/tmp/openclash_config.tmp`、`/tmp/openclash.change` 后执行 `restart`，才完成配置转换。更新配置时应核对 `/etc/openclash/campus-lan.yaml` 的节点数，不能只看进程是否存在。
- Windows 当前仍运行 Clash Verge 的 TUN。该设备可能同时经过本地和路由器代理；若希望仅由路由器处理，应在 Clash Verge 中关闭 TUN，再验证 Windows 的国外访问与校园网直连。
