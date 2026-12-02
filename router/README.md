# cnkrouter —— 校园网认证客户端（路由器端）

把 CampusNet-Keeper 里**已经被真机验证过的那套协议逻辑**改写成一个能在路由器上跑的
小客户端：路由器自己完成门户认证，家里所有设备通过 NAT 共享这一个会话。

> 本目录是**独立子工程**，不改动仓库根目录里已完成的 Windows 程序。

---

## 一、路由器内存要多大（结论）

**128 MB 内存 / 16 MB Flash 是推荐配置；64 MB 能跑但紧。**

| 方案 | 客户端常驻内存 | 建议整机 RAM | 说明 |
|---|---|---|---|
| **本 C 客户端（推荐）** | **2 – 4 MB** | **128 MB** | 无 Python / 无 OpenSSL / 无 curl 依赖；musl 静态约 40–80 KB（估算，Windows 构建实测 240 KB） |
| shell 版（curl + openssl-util） | 每次调用 4 – 6 MB（瞬时） | 128 MB | 省事但 Flash 多 ~1 MB，且每次认证 fork 两个进程 |
| Python 版 | 12 – 20 MB | 256 MB | 解释器本身就吃掉小路由器的余量 |
| 原 Windows 程序 | — | 不适用 | Win32 + .NET(Avalonia)，架构上不可能跑在路由器上 |

整机内存去向（OpenWrt 23.05 实测口径）：

| 组成 | 典型占用 |
|---|---|
| 内核 + 基础系统（无 LuCI） | 22 – 30 MB |
| dnsmasq + firewall + hostapd（WiFi） | 6 – 10 MB |
| cnkrouter 客户端 | 2 – 4 MB |
| NAT 连接跟踪（8 台设备，500–2000 条） | 0.5 – 2 MB |
| LuCI 页面（只在打开时） | 4 – 8 MB |

因此：**64 MB = 能跑（别装 LuCI 或只用精简固件）；128 MB = 舒服（够跑基础伪装）；
256 MB = 想上 UA3F 就往这走**（UA3F 单项常驻 45.6 MB，见第六节）。

> 内存数字的来路：客户端全部用固定缓冲区，循环里不做堆分配，静态数据只有几张
> AES 表（约 1 KB）；Linux/musl 下 RSS 通常 2–4 MB（大头是 libc 的共享页）。
> 本机 Windows 构建实测工作集 10 MB，其中大部分是 ws2_32/dnsapi 等系统 DLL 的共享页，
> 不代表路由器上的占用。若你有更精确的 `busybox top` 数据，以实测为准。
Flash 才是硬门槛：**8 MB 的机器装不下 LuCI + 额外包，务必选 ≥16 MB 的型号。**

CPU 不用考虑：每 30 秒一轮探测（3 个 HTTP GET + 一次 320 字节 AES），MIPS 580 MHz 上耗时 < 5 ms。

### 挑机器只看三行

1. **OpenWrt 官方支持**（[Table of Hardware](https://openwrt.org/toh/start) 能查到型号）；
   或能刷 Padavan/ImmortalWrt。
2. **Flash ≥ 16 MB**（8 MB 的机器连 LuCI 都装不下，别买）。
3. **RAM ≥ 128 MB**（64 MB 能跑，但一次 `opkg install` 就可能 OOM）。

常见坑：运营商定制机/百元"1200M"多是 8 MB + 64 MB，刷完 OpenWrt 装不了几个包。

> ⚠ 内存大小和"能不能多设备"**没有关系**。限制是账号的**在线会话数**，不是路由器资源。
> 路由器要做的只有两件事：① 自己登录一次（占住那唯一会话）；② NAT 让所有设备共用这个出口。

---

## 二、为什么这样能多设备共享

校园网"限一台设备"通常是**按账号会话**计数：谁登录，AC 就记住那个 IP/MAC，之后只放行它。
路由器做网关时：

```
手机 ─┐
电脑 ─┼─ WiFi ─→ 路由器(NAT) ─→ 校园网 ─→ 只看到 1 个 IP / 1 个 MAC
平板 ─┘                 ↑
                  本客户端在这里登录
```

只要**登录是路由器自己发起的**，AC 记录的就是路由器的 WAN 口 IP/MAC，所有终端共享它。
这也是为什么必须把认证逻辑搬进路由器——Windows 程序登录占住的是电脑那台设备。

登录报文里 `wlan_user_ip` 取自 `chkstatus`（即 AC 看到的源地址），路由器上就是 WAN IP，
与原实现完全一致，不需要额外改动。

---

## 三、从 Windows 版搬过来的东西（以及为什么不能直接编译）

原程序是 Win32（Winsock / 命名管道 / 托盘 / 注册表）+ Avalonia 界面，**一行都不能直接
编译到 MIPS/ARM 上**。真正可移植的是协议与策略，本目录是它们的精简重写：

| Windows 版 | 路由器版 | 搬过来的关键点 |
|---|---|---|
| `auth/DrcomAuth.cpp` | `src/portal.c` | `chkstatus` → `loadConfig(rcn)` → `login(AES-128-ECB params)`；老式 `c=ACSetting` 回退 |
| `core/Crypto.cpp` | `src/crypto.c` | AES-128-ECB + PKCS7 + Base64，**516 组随机向量与 BCrypt 实现逐字节相同** |
| `core/Probe.cpp` | `src/portal.c` | 204 / 3xx 异主机 / 200 正文标识；`msftncsi` 与苹果探测页在本网都不可靠，默认改用 `generate_204`（见第七节） |
| `core/Scheduler.cpp` | `src/main.c` | 离线 3 秒快重探、失败退避 15/30/60/120/300、凭据错误停机、连续 3 次失败判非校园网 |
| `main.cpp` 登录后复测 | `wait_online()` | 登录成功后再轮询 5×1.5 秒——AC 放行有秒级延迟，探一次会假失败 |

两个容易踩的语义坑也一并搬了：

1. **「终端IP已在线」要按成功处理**。真实响应是 `result:0` + `ret_code:2` +
   `msg:"终端IP已在线！"`；当失败处理会让守护进程以为密码错而永久停摆。
2. **老式通道的 `userid error2` 不能当凭据错误**。本部署的老式通道无论密码对错都回 error2，
   只有确认新式接口不存在时才采信它。

---

## 四、部署（OpenWrt）

### 1. 编译

```sh
# 用 OpenWrt SDK（版本要和路由器固件一致）
sh scripts/build_openwrt.sh /path/to/openwrt-sdk
# 产物：$SDK/bin/packages/<arch>/base/cnkrouter_0.1.0-1_*.ipk
```

没有 SDK 也可以直接交叉编译：

```sh
make CROSS=mipsel-openwrt-linux-musl- STATIC=1
# 或 aarch64-openwrt-linux-musl- / arm-openwrt-linux-musl-
```

### 2. 安装

```sh
# A. ipk
opkg install /tmp/cnkrouter_0.1.0-1_mipsel_24kc.ipk

# B. 或手工推（见 scripts/install_openwrt.sh）
```

### 3. 配置

```sh
vi /etc/config/cnkrouter     # 填 username / password / auth_url
chmod 600 /etc/config/cnkrouter
/etc/init.d/cnkrouter enable
/etc/init.d/cnkrouter start
logread -e cnkrouter -f
```

`auth_url` 是浏览器被劫持后跳到的那个地址（示例 `http://10.0.0.1/`，填你实际看到的那个；
仓库里一律用这个占位地址，真实门户地址不入库）。
`isp` 决定账号后缀：`campus`（不带）、`cmcc`（@cmcc）、`telecom`（@dx）、`unicom`（@lt）。

**日志去哪了**（2026-11-24 R3）：两个出口，职责不同 ——

| 出口 | 内容 | 位置 |
|---|---|---|
| 文件 | **详细历史**（含 DEBUG），按天一个 `YYYY-MM-DD.log`，`chmod 600` | `log_dir`（默认 `/mnt/data/log/cnkrouter`） |
| 系统日志 | **只写关键状态与告警**（INFO / WARN / ERROR） | `logread -e cnkrouter`（procd 收 stderr；logd 只有 128KB 环形缓冲） |

持久盘不可用时自动回退 `/tmp/cnkrouter`（tmpfs，吃内存不吃 flash，且只写 INFO 及以上），
并用 WARN 告知（每小时最多一条）。**不会往 overlay/flash 上找地方写**，不会把系统盘写满；
两个目录都不可用时就只写系统日志，进程照常跑。
守护进程每 5 分钟重试持久日志目录，恢复后自动回切并记录一条事件；故障期间写进 tmpfs 的历史文件不会搬运。
配置路径位于 `/mnt/data` 时，先确认该目录是挂载点，避免磁盘缺席时把日志目录建到 overlay。

### 4. 验证

```sh
cnkrouter --config=/var/etc/cnkrouter.conf --probe   # 0=在线 2=门户 3=离线
cnkrouter --config=/var/etc/cnkrouter.conf --once    # 完整走一遍并复测
cnkrouter --config=/var/etc/cnkrouter.conf --check-config  # 离线预检，不联网、不回显密码
# 只读采集诊断日志（脱敏后输出；默认最近 15 分钟，也可 --around="2026-11-25 13:00:00" 取前后各 2 分钟）
# 脱敏在写盘前完成：账号/凭据、门户参数、IP、MAC（含 ARP 快照 lladdr 与截断形态）、12 位数字
cnkrouter --config=/var/etc/cnkrouter.conf --diagnose --minutes=15 --out=/tmp/diag.log
# 回退日志目录默认 /tmp/cnkrouter；测试/特殊部署可加 --fallback=<目录>
# 系统日志来源：默认 logread -e cnkrouter，按时间窗过滤；未采集会在头部写明原因
# 文件日志为空但系统日志有记录时仍会导出；两者都空会打「未采集到任何日志」警告
# 测试/特殊部署可用 --syslog-file=<已抓好的 logread 输出> 替代系统日志
cnkrouter --selftest                                  # 不联网，验 AES/Base64/URL/JSON
cnkrouter --version                                  # 版本 + git 提交 + 构建时间
```

> **换版先核对身份**：`--version` 输出形如 `0.1.0 (git d7e234d, built 2026-11-10T05:30:00Z)`，
> 短哈希与构建时间由 Makefile / CMake / SDK 在编译时注入，CI 会用 `strings` 断言版本戳
> 确实烧进了 aarch64 产物。真机上跑一次 `--version` 与发版产物对照，就能确认跑的是哪个提交 ——
> 2026-11-10 审查发现真机二进制与仓库里 4 份留存产物的哈希全不同，而旧版 `--version` 只有
> `0.1.0`，完全无法追溯，这条就是为此加的。

---

### 非 OpenWrt 固件

本客户端是纯 libc 的静态二进制，Padavan（老毛子）、ImmortalWrt、普通 Linux 都能跑：

```sh
# 例：Padavan 把二进制放 /etc/storage（重启保留），在「自定义脚本」里加
/etc/storage/cnkrouter --daemon --config=/etc/storage/cnkrouter.conf &
```

---

## 五、真机实录（2026-10-29，京东云亚瑟 AX1800 Pro）

固件 **Kwrt 24.10.4**（OpenWrt 系）、`aarch64`、target `qualcommax/ipq60xx`、
RAM 414 MB、overlay 1.9 G。WAN 为 DHCP（校园网下发私网段），LAN 走固件默认网关
（具体地址属现场信息，不在此记录）。

### 交叉编译（本机无 gcc，走 CI）

`.github/workflows/ci.yml` 的 `router` job 会自动产出 **aarch64-musl 纯静态**二进制
（`852 KB`，`readelf -d` 无 NEEDED）。工具链来自 **OpenWrt 官方 SDK**：

```sh
# musl.cc 从 GitHub runner 连不上（curl 28 超时），zig 的 Releases 只有源码包，
# 所以用官方 SDK 里的 aarch64-musl 工具链（与路由器 libc 同源）
URL=https://downloads.openwrt.org/releases/24.10.4/targets/qualcommax/ipq807x/openwrt-sdk-24.10.4-qualcommax-ipq807x_gcc-13.3.0_musl.Linux-x86_64.tar.zst
curl -fsSL -o /tmp/sdk.tar.zst "$URL" && sudo tar --zstd -xf /tmp/sdk.tar.zst -C /opt/sdk --strip-components=1
GCC=$(ls /opt/sdk/staging_dir/toolchain-*/bin/aarch64-*-gcc | head -1)
make OUT=build-aarch64 CC="$GCC" STATIC=1
```

### 安装（手工推，路由器无 sftp-server）

```sh
# 二进制与脚本（脚本必须是 LF 行尾！见下）
scp 不适用时用 exec + base64 分块：见仓库 build/.rput.py（本地工具，不入库）
/usr/bin/cnkrouter            755
/etc/init.d/cnkrouter         755
/etc/hotplug.d/iface/90-cnkrouter 755
/etc/config/cnkrouter         600   ← 含明文密码，必须 600
/etc/init.d/cnkrouter enable && /etc/init.d/cnkrouter start
```

### 实测结果

| 项 | 结果 |
|---|---|
| `--selftest`（不联网） | AES FIPS-197 / Base64 / URL 全过 |
| `--probe` | `online 探测目标可达（HTTP 204）`，退出码 0 |
| 常驻内存 | **VSZ 284 KB**（ps 的 VSZ 列；RSS 更低） |
| 启动到稳定 | 秒级；日志只有两行（启动参数 + 网络在线） |
| 在线时行为 | **只巡检、不登录**（探测间隔默认 30 s；排查期本机曾临时设 10 s，2026-11-10 已统一回 30 s），对现有会话零干扰 |
| 断网恢复 | 由 `hotplug` 在 `wan ifup` 后 restart，恢复时间从"最多 5 分钟"压到秒级 |

### 三个真机才暴露的坑

1. **CRLF 会让 init 脚本彻底失效**：`/etc/init.d/cnkrouter` 若带 `\r`，报
   `can't open '/etc/rc.common'`（路径末尾多了 `\r`）和 `line 7: \: not found`。
   仓库已加 `.gitattributes` 钉死 `router/**` 为 LF、`*.bat` 为 CRLF。
2. **`captive.apple.com` 在本网被 DNS 劫持**（CNAME 到 CDN），且上游 DNS 服务器就是 AC 自己，
   AC 一黑洞 DNS 和门户会一起挂；它的 200 + `Success` 也不能单独当"已认证"的证据。
   2026-11-09 起默认探测页换成 `generate_204`，并且**任何「可达」都只是第 1 层**，
   还要过 AC 复核（`chkstatus`）与出网验证才算在线（见第七节）。
3. **交接顺序**：如果电脑上还跑着 Windows 版守护进程，它经 NAT 出去的源 IP 就是路由器
   WAN IP —— 它才是"当前认证者"。正确顺序是**先启路由器客户端（在线时不登录）→ 观察
   → 再停电脑端**，两头不会抢会话。

只需要保证开机时 WAN 已就绪，或加一个 `sleep 10` 之类的等待。

## 六、防检测（可选，按需升级）

> 先摆正位置：本客户端 + NAT 已经解决了最主要的检测手段——**账号在线会话数**。
> AC 那边只有一个 IP / 一个 MAC。下面这些是"别让它通过指纹算出后面有几台设备"的加固，
> 属于锦上添花，**不是必需**。加得越多越容易被别的东西绊倒，够用就停。

### 第 0 层：IPv6（最容易漏，也最致命）

很多学校同时下发 IPv6，而 IPv6 **不做 NAT**：每台手机/电脑拿到的都是自己的全球地址。
AC 的流量表里一眼就是 N 个地址在同时跑——TTL 伪装得再好也没用。

```sh
./scripts/harden.sh --ipv6 off      # 阻断 IPv6 转发（最彻底，代价是家里没有 v6）
./scripts/harden.sh --ipv6 unify    # 保留 v6，只统一 hop limit（挡不住"数地址"）
```

若学校是 IPv6 单栈，`off` 会直接断网——先确认你能只用 v4 上网。

### 第 1 层：TTL 统一（基础，必做）

```sh
scp scripts/harden.sh root@路由器:/usr/sbin/cnkrouter-harden
ssh root@路由器 'chmod +x /usr/sbin/cnkrouter-harden && /usr/sbin/cnkrouter-harden --ttl 128'
```

这个脚本比常见教程多做一件事，而那正是最容易露馅的地方：

1. `postrouting` 把**出 WAN 的包**TTL 统一成 128（转发流量 + 路由器自身流量一起管）；
2. `net.ipv4.ip_default_ttl=128` —— **路由器自己发的包**（门户登录、DNS、NTP）也是 128。

只做 1 不做 2，AC 会看到同一个 IP 同时出现两种 TTL（转发 127、自产 64）。**一个 IP 出现两种
TTL，比不做伪装更像是"后面挂了设备"**。

选值原则：家里哪种系统多用就选哪个（Windows = 128，Android / iOS / Linux = 64）。
关键是**全屋一致**，具体数值次要。

- OpenWrt 22.03+（fw4/nftables）走 `/etc/nftables.d/10-cnkrouter.nft`，`fw4 reload` 即生效；
- 旧固件（LEDE/Lean，iptables）走 `mangle` 链 + `/etc/rc.local` 开机自启；
- 两者都做了**生效校验**，没装上会明说，不会假装成功。

验证：`/usr/sbin/cnkrouter-harden --status`，再从手机访问任意显示 TTL 的站点对照。

### 第 2 层：UA 统一（UA2F）

Dr.COM 的多终端判定常看 HTTP 请求里的 UA（`Windows NT 10.0` / `Android 14` / `iPhone`
混着来，一目了然）。UA2F 是 C 写的 netfilter 队列程序，把 HTTP 的 UA 就地改写成固定值
（长度不变，用空格补齐/截断）：

```sh
opkg update && opkg install ua2f luci-app-ua2f
uci set ua2f.enabled.enabled=1
uci set ua2f.main.custom_ua='Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36'
uci commit ua2f && service ua2f enable && service ua2f restart
logread | grep UA2F
```

**常驻内存 2.5 MB**（官方 benchmark，REDIRECT 模式）。128 MB 的机器毫无压力。

一个常见误解要澄清：UA2F **只对明文 HTTP 有效**。HTTPS 的 UA 在 TLS 里，AC 根本看不到——
所以"HTTPS UA 检测"这个说法本身不成立。AC 在 HTTPS 上能看到的是 **TLS ClientHello 指纹
（JA3/JA4）和 SNI**，那不是 UA，UA2F 也改不了。

### 第 3 层：TCP 时间戳（进阶，先试便宜的）

不同系统的 TCP 时间戳行为（频率/偏移）能被 p0f 一类工具识别。两条路，代价差 20 倍：

| 做法 | 常驻内存 | 说明 |
|---|---|---|
| `TCPOPTSTRIP`（本脚本 `--strip-timestamp`） | **0**（纯内核规则） | 需装 `iptables` 且内核带 `xt_TCPOPTSTRIP`；没有会明确报错，不静默 |
| UA3F 的 L3 重写 | **45.6 MB** | Go 写的完整重写代理，L3 可改 TTL / IPID / 时间戳 / TCP 窗口，另有 desync 抗 DPI |

官方 benchmark（1 KiB 响应、并发 128）：UA2F **2.5 MB** vs UA3F **45.6 MB**。
在 128 MB 的机器上 UA3F 要吃掉近四成内存，**要上 UA3F 建议整机 256 MB**——
这也是前面内存表里"128 MB 够用"和"想折腾就 256 MB"的分界线。

UA3F 能改 HTTPS，靠的是**自己做 MITM**：生成一张 CA，**每台设备都要装这张证书**，
否则一堆站点报证书错误。这是它"能改 HTTPS"的真实代价，不是装个插件就完事。

### 什么时候才该升级

只上第 0 + 1 层，跑 3–5 天，看这些信号再决定：

| 现象 | 含义 | 下一步 |
|---|---|---|
| `logread -e cnkrouter` 频繁"检测到门户劫持" | 会话被 AC 主动踢 | 加 UA2F |
| 能上网但速度被压得很低 | 限速而非踢线 | 很可能命中共享判定，加 UA2F |
| 每隔固定时间必须重新认证 | AC 有定时巡检 | 同上 |
| 一切正常 | — | **别加东西**，越少越稳 |

### 必须承认的边界

以上都是"对抗检测"，不是"消除共享行为"。如果学校做**应用层并发特征分析**（同账号在不同
设备上的登录/心跳时序、DNS 查询模式、连接数与终端数不符），路由器层面的伪装挡不住；
那时唯一有效的手段是把所有流量塞进一条加密隧道（VPN / 代理），让 AC 只看到一条连接——
但校园网通常也会限制或审计这类隧道，延迟也会变差。到这一步就不是"配置问题"，
而是"要不要继续"的问题了。

**合规提醒**：多数学校的"限一台设备"是计费/授权条款，用 NAT 共享属于绕过，被检测到通常
是强制下线、限速或约谈，极端情况停用账号。学校若提供"多设备套餐"，走正规途径最省心。

**别开二级 NAT**（路由器接路由器、WiFi 中继）：多一层地址转换只会多一个破绽。

---

## 七、运维脚本与诊断（2026-11 新增）

### cnk-traffic —— 按设备统计上下行流量

记录家里每台设备用了多少流量，用 **nftables named counter** 在 forward 链按 LAN 设备 IP
精确统计字节数（不用 conntrack：那是连接级、短连接会漏算）。

```sh
# cron 每 5 分钟采样一次（随 ipk 安装，也可手工注册）
*/5 * * * * /usr/bin/cnk-traffic

# 看今天的流量
cat /mnt/data/log/cnkrouter/traffic/$(date +%F).log
```

日志每行：`HH:MM:SS <主机名> <IP> up=<字节> dn=<字节>`（主机名取自 DHCP 租约，新设备自动出现）。
增量 = 本次累计 − 上次累计，累计值存在同目录 `state`。日志**保留 3 天**（独立于主日志的 7 天）。

### cnk-cleanup —— 旧日志清理

建议 cron 每天跑一次（**不带参数**，天数由配置决定）：

    echo '17 4 * * * /usr/bin/cnk-cleanup >/dev/null 2>&1' >> /etc/crontabs/root

目录与保留天数取自**生效配置** `/var/etc/cnkrouter.conf` 的 `log_dir` / `log_keep_days`
（改了 UCI 就跟着变，不用改脚本）。只删该目录**顶层**的 `YYYY-MM-DD.log` 与
`blips-YYYY-MM-DD.log`，不递归、不碰 `traffic/`（归 cnk-traffic），也不再去清 `/tmp` 顶层
——那里是系统和别的程序的地方。回退目录 `/tmp/cnkrouter` 固定留 1 天。

先看会删什么（不真删）：

    cnk-cleanup --dry-run

### 会话回收取证

AC 偶发把路由器 WAN IP 的转发面黑洞（表现为手机/电脑「加载 5~7 秒才恢复」，DNS 服务器就是 AC 自己，
一黑洞 DNS+门户一起挂）。客户端内置了取证：离线判层前回放最近 8 次 chkstatus 快照 + 现场再问一次 AC。

```sh
grep -A 12 "【取证】AC 复核历史" /mnt/data/log/cnkrouter/$(date +%F).log
```

三种死法（按 2026-11-10 真机 8 天日志的可靠性排序）：

1. **共享封禁/黑洞**（最常见）：`result` 恒为 1、各字段纹丝不动，但出网 / 门户 / AC 突然全不可达；
2. **MAC 绑定冲突**：`olmac` / `ss1` 突变；
3. **会话到期**：`result 1→0`（8 天里只出现过 1 次）。

⚠ 两个字段别再用错：`oltime` 在本部署**恒为固定值 864060**，跨多次换 IP 也不复位，不能当
「会话到期复位」的信号；`v4ip` 随 WAN 换 IP 变化，是链路信息而不是会话指纹。
日志里的 `olmac` / `ss1` 现在打印成 8 位稳定哈希摘要 —— 真实 MAC 不落盘，但「有没有突变」
照样能比；守护进程新写的日志文件也会 `chmod 600`（里面还有 WAN IP 与门户地址，别外发原始日志）。

**恢复时延实测**：单次软拔插本身 7~10 秒（09:54 那次 71 秒，因为第一次 down/up 后 WAN
40 秒没就绪，又拉了一次）。但 11-10 09:51 那次端到端是 **3 分 28 秒**：旧版判出「僵尸会话」
后会硬睡 60 秒，期间完全不探测，正好错过门户从「可达」恶化到「不可达」的窗口，链路层自愈
因此被推迟。现在 0 档只等 2 秒就继续采样，换 IP 统一由 `link_recovery` 负责（删掉了
`inuse_action>=2` 那套 ubus 实现），不再有两套自愈并存。

### 探测地址与三层判定（2026-11-09 改造）

原默认的 `http://captive.apple.com/hotspot-detect.html` + `probe_expect=Success` 在本网有两个问题：
苹果域名被 DNS 劫持到 CDN；上游 DNS 服务器就是 AC 自己，AC 一黑洞 DNS 和门户一起挂。
探测间隔降到 10 s 后，`域名解析失败：captive.apple.com` 被大量放大，反而掩盖了真正的故障。

现在默认改成：

```sh
option probe_url 'http://connectivitycheck.platform.hicloud.com/generate_204'
option probe_expect ''
```

两个候选地址真机实测（2026-11-09，路由器直出）：

| 地址 | 状态码 | 耗时 | 重定向 |
|---|---|---|---|
| `http://connectivitycheck.platform.hicloud.com/generate_204` | 204 | 0.038 s | 0 |
| `http://connect.rom.miui.com/generate_204` | 204 | 0.084 s | 0 |

选 hicloud 作探测页，MIUI 保留为**出网验证**的独立目标（刻意用不同域名，避免同一 CDN
同时挂掉时把「探测通」误当成「能上网」）。

> ⚠ **204 分支绝不能直接判在线。** 老逻辑里 `status == 204` 是短路返回 `NET_ONLINE` 的，
> 换成 `generate_204` 后就会绕过 AC 复核与出网验证，僵尸会话永远查不出来。现在 204、
> 200+预期标识、同主机 3xx 三条「可达」分支统一走：

```text
第 1 层 探测页可达（204 / 200+预期标识 / 同主机 3xx）
   ↓
第 2 层 AC 复核 chkstatus：result=1 继续；=0 判离线；查不出(-1) 不干预
   ↓
第 3 层 出网验证：MIUI generate_204 或 baidu robots.txt
        「有响应但内容不对」= 疑似僵尸会话(0)；「一个都搭不上」= 判不出来(-1)，维持在线
```

默认值同步改了 4 处：`src/main.c` 的 `config_defaults()`、UCI 模板
`files/etc/config/cnkrouter`、`files/etc/init.d/cnkrouter` 的 `config_get`，以及本地部署脚本
`build/.deploy_conf.py`。2026-11-10 把探测间隔三处统一回 **30 s**（`config_load` 对 <10 也钳回 30）：
排查期那个 10 s 会让 DNS 抖动一天刷出 88 条失败日志，而黑洞发现并不更快。

**改配置 vs 换二进制，动作不一样**（2026-11-24 R2）：

| 场景 | 命令 | 发生什么 |
|---|---|---|
| 改 UCI（账号 / 探测参数 / 日志级别） | `uci commit cnkrouter`，再 `/etc/init.d/cnkrouter reload` | 重新渲染 `/var/etc/cnkrouter.conf`（写临时文件 → 校验 → 原子替换）→ `SIGHUP` → 进程在**新配置对象**上解析，成功才整体切换；`log_level` / `log_dir` 当场生效；退避与「凭据错误已停止」状态归零 |
| 换 `cnkrouter` 二进制 | `/etc/init.d/cnkrouter restart` | 停进程 → 重新渲染 → 起新二进制。**`reload` 不会替换二进制**，内存里跑的还是旧的 |
| 换 init.d 脚本本身 | 单独推 `/etc/init.d/cnkrouter`，再 `restart` | 真机的 init.d 不随 ipk 二进制度新（历史坑：只推二进制，渲染配置里残留旧默认值） |

坏配置不会打断服务：渲染结果校验不过（值含换行、键数不对、写不进去）时 `reload` 直接失败返回，
**不发 SIGHUP**；守护进程继续用手上的旧配置，退避与停止状态一动不动。R2 之前有三处会骗人 ——
init.d 直接覆盖正在生效的配置文件、`config_load` 就地改写调用方配置（坏行之前的字段已生效）、
reload 失败也照样重置退避。

### 检查网络是否正常连通：7 种手段（真机实测）

单看一个 `ping` 或一个 HTTP 请求都不够：本网 DNS 就是 AC，AC 黑洞时 DNS、门户、外网一起挂；
反过来「探测页通 + AC 说在线」也可能是僵尸会话。按层次从下往上查：

| 层 | 手段（路由器上执行） | 能说明什么 | 不能说明什么 |
|---|---|---|---|
| L0 链路 | `ip -4 addr show wan \| grep inet`；`ip neigh show dev wan \| grep <网关>`；`ping -c 1 -W 1 <网关>` | WAN 是否拿到地址、网关 ARP 是否解析、二层是否通 | 完全不能说明有没有认证 |
| L1 DNS | `cat /etc/resolv.conf`；`nslookup connectivitycheck.platform.hicloud.com` | 上游 DNS 是否应答（本网上游就是 AC，一挂全挂） | 解析成功 ≠ 能出网 |
| L2 探测页 | `wget -S -O /dev/null -T 5 <probe_url> 2>&1 \| grep -i 'HTTP/'` | 是否返回 204；有没有被劫持成 302 / 200 门户页 | 204 也可能被中间盒伪造 |
| L3 AC 视角 | `wget -qO- -T 5 'http://<portal>/drcom/chkstatus?callback=cnkwd&jsVersion=4.X&lang=zh'` | AC 认不认这个会话（`result`）、它记的 `v4ip`/`oltime`/MAC 字段 | `result=1` ≠ 转发面没被黑洞 |
| L4 出网验证 | `wget -q -O /dev/null -T 5 http://connect.rom.miui.com/generate_204; echo $?`，再看 `www.baidu.com/robots.txt` | 真的能不能打开外网 | 两个都解析失败时是「判不出来」，不是「已断网」 |
| L5 三层合一 | `cnkrouter --config=/var/etc/cnkrouter.conf --probe; echo $?` | **最接近真实判定**：一次跑完 L2+L3+L4，退出码 0=在线 / 2=门户 / 3=离线 | 只是瞬时快照，短黑洞可能正好错过 |
| L6 历史 | `grep -E 'WARN\|ERROR' /mnt/data/log/cnkrouter/$(date +%F).log`；`grep '离线：' ... \| tail`；`logread -e cnkrouter` | 过去几小时掉过几次、哪种死法、有没有触发软拔插 | 事后证据，不能替代当下判定 |
| L7 流量面 | `cat /mnt/data/log/cnkrouter/traffic/$(date +%F).log`；`nft list counters table inet cnkstat` | 终端有没有真实字节在转发 | 计数为 0 也可能只是设备没在用 |

判定口径（与客户端状态机一致）：

- **L0 就不通** → 物理/链路问题，走 `handle_link_down` 软拔插换 IP；
- **L0 通、L2 拿到 302 到门户** → 未认证，该登录；
- **L2 通、L3 `result=0`** → AC 会话已被回收，重新登录；
- **L2 通、L3 `result=1`、L4 内容不符** → 僵尸会话 / 转发面黑洞；
- **L2/L3/L4 全都超时** → 大概率整段黑洞，先取证再决定是否换 IP；
- **只有 DNS 解析失败、1~15 s 内自己恢复** → 瞬时抖动，不需要任何动作。

两个 busybox 坑：`wget` 的 `-w` 是 `--wait`（等待一段时间），**不是** curl 的 `--write-out`
（实测报 `--wait: Invalid time period`），要看状态码得用 `-S ... 2>&1 | grep -i 'HTTP/'`；
`-T 5` 才是超时。另外 `nslookup` 输出里的 CNAME 链只是 CDN 调度，不代表被劫持到门户页——
认 302 的 `Location` 才算。

本次实测（2026-11-09 23:24）：L0 网关 `REACHABLE` / ping 0% 丢包、L2 `204 No Content`、
L3 `result=1`、L4 两个目标 rc=0、L5 `online 探测目标可达（HTTP 204）` rc=0、L7 counter 持续增长。

### DNS 抖动识别与缓存兜底（2026-11-10）

本网上游 DNS 服务器就是 AC：AC 短黑洞时 DNS 先挂、1~2 秒又自己好。旧逻辑把
「域名解析失败」一律判 `NET_OFFLINE`，于是刷离线日志、累计 `offline_streak`，
甚至触发一次多余登录（11-10 15:16 实录：复测第 1 次就通）。当天 96 次解析失败里
绝大多数是这种无害抖动。

**阶段 A · IP 直连旁证**：`chkstatus` 与门户首页都走 `auth_url`（IP 直连），
DNS 挂掉时依然可用。第 1 层因 DNS 失败时，只有「AC 复核 `result=1` **且**
门户有 HTTP 响应」两条同时成立，才返回新状态 `NET_DNS`（输出 `dns_degraded`）：
保持在线、不计离线、限频告警，守护以 1.5 秒快重探观察，连续 3 轮（约 4.5 秒，
与旧版离线判定同量级）仍解析不了就降级按真实离线分层。任一旁证失败一律照旧离线。

> 这条旁路**只在第 1 层是 DNS 失败时生效**，204 / 200 / 3xx 三层判定原样保留，
> 不会绕过僵尸会话检测；整段黑洞时 chkstatus 也不响应，旁证必失败，照样软拔插。

**阶段 B · DNS 结果缓存**：`sock_connect` 每次解析成功就把 `host → IP` 存进固定
8 槽缓存（TTL 1 小时、单调时钟、不占堆）。第 1 层 DNS 失败时先用缓存 IP 直连重试，
请求里保留原 `Host` 头（CDN 靠它选站点）；过期宁可不用，避免拿失效 CDN 地址造假故障。
缓存来自本进程自己解析成功的结果，**不硬编码任何公网 IP**。

`--probe` 对 `NET_DNS` 返回 0 并输出 `dns_degraded`。自检覆盖原因码分类与缓存
命中/覆盖/过期/清空；e2e 用 `.invalid` 保留域名制造真实解析失败，验证
「旁证通 → 观察态」与「旁证断 → 离线」两条路径。

---

### cnk-blip —— 短中断取证（2026-11-13 新增）

主程序 `probe_interval=30` + 在线静默 + traffic 5 分钟采样，抓不到 1~2 秒的转发面瞬时中断。
`cnk-blip`（随 ipk 装到 `/usr/bin/`）是**纯观测**探针，不干预状态机、不触发登录/换 IP：

- 每秒 ICMP RTT、每 5 秒 DNS、每 10 秒 HTTP（项目自己的 `generate_204`）；
  **≥2 个维度同时异常、连续 2 轮**才记 `BEGIN/END` 故障事件；单维慢样本或丢包
  每个心跳窗口最多记一条 `SLOW_SAMPLE` 和采样明细，不触发认证或换 IP；
- 每 30 秒一条 `HEARTBEAT` 基线，无故障也有数据；事件时 dump 前 60 秒逐秒采样 +
  ARP / AC `chkstatus` / conntrack / load / WAN IP 快照；
- 日志按天写入 `/mnt/data/log/cnkrouter/blips-YYYY-MM-DD.log`（**600**：里面有 WAN IP、
  网关 ARP 与 AC 回包字段）；数据盘未挂载时写 `/tmp/cnkrouter`，恢复后自动回切。
  `flock` 保证单实例。
  这些原始日志**只在本机**；需要外发时走 `--diagnose`，MAC/IP/账号在写盘前脱敏。

ipk **只安装文件、不写 cron**：装包与升级都不会自动开启探针（默认不启动）。
启用（crond 自动重读，不用 `restart cnkrouter`）：

    echo '* * * * * /bin/sh /usr/bin/cnk-blip' >> /etc/crontabs/root

停用：删掉该行并 kill 进程即可，不必改 UCI。判读：`rtt` 抬升=转发面变慢；
`dns_max` 抬升=上游 AC DNS；`http` 单独失败要对照主日志确认，别直接当断网；
`ct` 逼近 65535 或 `load` 飙升才是路由器自身瓶颈。

## 八、已知限制

| 限制 | 说明 |
|---|---|
| 只实现 Dr.COM | 锐捷 / 深澜 / 通用表单在 Windows 版里有，本目录未移植 |
| 只支持 `http://` 门户 | 本实现不带 TLS；https 门户需另加 mbedTLS（Flash +~200 KB，RAM +~1 MB） |
| 无 UDP 心跳 | 本部署实测不需要（会话由 AC 按活跃度维持，每轮探测就是保活）；若某部署要求 20 秒 UDP 心跳，需另行移植 |
| 验证码 / 二次验证 | 无法自动通过 |
| 门户改版 | 端点或字段变了就要跟着改（改 `src/portal.c`） |

---

## 九、目录

```
router/
├── src/                 客户端源码（4 个 .c，无第三方依赖）
│   ├── crypto.c         AES-128-ECB / PKCS7 / Base64 / URL 编码 / JSON 转义
│   ├── net.c            精简 HTTP 客户端（socket + select，支持 Content-Length 与 chunked）
│   ├── portal.c         探测判定 + Dr.COM 认证（新式 API + 老式回退）
│   └── main.c           配置解析 / CLI / 守护状态机
├── tests/
│   ├── aes_crosscheck.cpp  与主项目 BCrypt 实现逐字节比对（Windows 上跑）
│   └── e2e_test.py         本地模拟门户，**真的解密 params 并逐字段断言**
├── packaging/openwrt/   ipk 打包（procd 服务 + UCI 配置 + hotplug）
│   └── files/usr/bin/   随包安装的运维脚本：
│       ├── cnk-cleanup  旧日志清理（cron 每天 4 点，主日志保留 7 天）
│       ├── cnk-traffic  按设备流量统计（cron 每 5 分钟，日志保留 3 天）
│       └── cnk-blip     短中断取证探针（**默认不启动**，手动加 cron，见下文）
├── scripts/
│   ├── build_win.bat    Windows 上构建（开发验证用）
│   ├── build_openwrt.sh SDK 交叉编译
│   ├── verify_ipk.sh    ipk 安装清单 / 权限验收（CI 与本地共用）
│   ├── install_openwrt.sh 推到路由器
│   └── harden.sh        TTL 统一 / IPv6 / TCP 时间戳（防检测，见第六节）
├── CMakeLists.txt       Windows 开发构建
└── Makefile             Linux / musl 构建
```

### 自测

```sh
make test            # --selftest + e2e（e2e 需要 python3，不联网）
```

Windows 上：

```bat
scripts\build_win.bat
build\cnkrouter.exe --selftest
python tests\e2e_test.py build\cnkrouter.exe
build\aes_crosscheck.exe
```

`e2e_test.py` 里的 AES 解密是**纯 Python 独立实现**，启动时先跑 FIPS-197 向量自校验；
它会把客户端发来的 `params` 解密并逐字段断言 `user_account`（含 `,0,` 前缀与 `@cmcc` 后缀）、
`wlan_user_ip`、`rcn`、`login_method` —— 不是"客户端自己说自己成功"。
