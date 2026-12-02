# CampusNet-Keeper

校园网认证与断线重连工具。Windows 端提供守护进程和设置界面；OpenWrt 端由路由器登录校园网，让连接到路由器的设备共享会话。

**当前版本：v0.2.2** · [下载 Windows 版](https://github.com/LunaRime/CampusNet-Keeper/releases/tag/v0.2.2) · [查看全部版本](https://github.com/LunaRime/CampusNet-Keeper/releases)

## 选择运行方式

| 场景 | 使用 | 说明 |
| --- | --- | --- |
| 一台 Windows 电脑需要自动重连 | Windows 完整版 | 原生守护进程与 Avalonia 设置界面封装在同一个 exe 中；设置界面需要 .NET 10 运行时。 |
| Windows 只需要守护进程或命令行 | Windows 精简版 | 不含设置界面，也不需要 .NET；可通过命令行和配置文件使用。 |
| 手机、电脑等设备经同一路由器上网 | [OpenWrt 路由器端](https://github.com/LunaRime/CampusNet-Keeper/blob/main/router/README.md) | 路由器自行认证并共享其出口会话；它是独立子工程，不包含在 Windows 发布包中。 |

Windows 发布页提供 `full-win-x64.zip` 和 `lite-win-x64.zip`。下载后解压运行，无需安装。路由器已承担认证时，连接在它后面的 Windows 电脑通常无需再启动 Windows 守护进程，以免重复登录同一账号。

> 本项目负责**校园网认证**。国外网站分流代理需另行安装 OpenClash/Mihomo；[路由器代理部署记录](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/2026-12-02-openclash-deployment.md)是一次真实设备部署示例，不含节点和订阅凭据。

## Windows 快速开始

1. 从 [v0.2.2 发布页](https://github.com/LunaRime/CampusNet-Keeper/releases/tag/v0.2.2)下载完整版并解压；需要设置界面时安装 [.NET 10 运行时](https://dotnet.microsoft.com/download/dotnet/10.0)。
2. 运行 `CampusNet-Keeper.exe`。程序启动守护进程并打开设置界面；在「配置档案」填写校园网认证地址、账号、运营商和密码，保存后设为生效。
3. 在概览页查看网络与守护状态。首次配置可用「测试登录」验证认证；若已登录，先从校园网门户注销再测试。异常时到「运行日志」导出已脱敏的诊断信息。

密码使用 Windows DPAPI 保存到当前电脑和账号，配置文件不包含可直接复用的密码。完整现场操作见 [Windows 实测指南](docs/M1-实测指南.md)。

### 常用命令

```powershell
./CampusNet-Keeper.exe --probe-now               # 立即检查网络
./CampusNet-Keeper.exe --detect                  # 识别认证系统
./CampusNet-Keeper.exe --test-login              # 测试登录；需先在门户注销
./CampusNet-Keeper.exe --autostart               # 静默驻留托盘
./CampusNet-Keeper.exe --version                 # 查看版本和构建戳
```

`--set-password --user=<账号>` 可从命令行录入密码；`--export-secret=<文件>` 与 `--import-secret=<文件>` 用于跨机迁移，口令从 `CNK_PASSPHRASE` 环境变量或交互输入获取。完整选项见 `--help`。

### Windows 端能做什么

- 探测页、认证控制器复核和出网验证依次判断连接状态，避免把门户页面或僵尸会话误判为在线。
- 主探测目标失败时尝试备用目标；切换网络后立即重新检查。自动重连支持暂停和恢复，暂停时仍继续探测。
- 概览页显示本机、网关、门户、互联网四段链路证据；日志可按故障时间窗导出并脱敏。
- 托盘显示状态，可打开设置、立即重连、暂停自动重连或退出。

配置位于 `%APPDATA%\CampusNet-Keeper\config.json`；密码库位于 `%LOCALAPPDATA%\CampusNet-Keeper\secret.json`；日志位于 `%APPDATA%\CampusNet-Keeper\logs`。

## OpenWrt 路由器端

`router/` 中的 `cnkrouter` 在路由器上执行校园网认证，并通过 NAT 为连接设备共享会话。它与 Windows 程序独立构建，目前支持 Dr.COM 的 HTTP 认证场景。路由器服务在启用配置前做预检，日志存储不可用时会回退，恢复后切回持久存储。

安装、配置、真机排障及监控脚本见 [路由器说明](https://github.com/LunaRime/CampusNet-Keeper/blob/main/router/README.md)。[真机验证记录](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/2026-12-02-openwrt-real-machine-test-plan.md)记录了 OpenWrt 设备上的服务、网络和回滚检查。

## 开发与验证

Windows 构建需要 Visual Studio 2022 的 C++ 桌面开发组件和 Windows SDK；构建完整界面还需要 .NET SDK 10。使用 PowerShell 7：

```powershell
pwsh -File build.ps1                  # 精简版 exe
pwsh -File build.ps1 -SingleExe       # 完整版 exe
pwsh -File scripts/package.ps1        # 构建并自检两个发布 zip
./build/Release/cnk_tests.exe         # C++ 测试
pwsh -File tools/check_ui_tokens.ps1  # UI 令牌检查
```

`scripts/package.ps1` 会解压刚生成的 zip，对其中的 exe 检查 `--version` 与 `--ui-info`；完整版还会校验内嵌界面载荷。构建戳中的 Git 提交和 UTC 时间可用 `--version` 核对。发布前还需执行：

```powershell
python docs/evidence/test_audit_redaction.py
python docs/evidence/audit_redaction.py
```

推送 `v*` tag 后，[GitHub Actions](https://github.com/LunaRime/CampusNet-Keeper/blob/main/.github/workflows/ci.yml)会核对 tag 与源码版本、运行 Windows 和 UI 门禁、构建两个 zip 并发布 Release。SHA-256 应以 CI 实际发布的产物为准。

## 支持范围与隐私

| 认证方式 | Windows | OpenWrt |
| --- | --- | --- |
| Dr.COM | 真实校园网验证 | 真实 OpenWrt 设备验证 |
| 锐捷 eportal、深澜 srun、通用表单 | 单元测试或模拟环境验证，尚无真实校园网验证 | 暂不支持 |

诊断导出会脱敏账号、凭据、门户参数和真实地址；原始认证请求与密码不应提交到仓库。Windows 的界面载荷仍需目标机器有 .NET 10 运行时；精简版没有设置界面。路由器端的 UA 伪装需要额外组件，IPv6 代理不在本项目认证客户端的支持范围内。

## 更多文档

- [Windows 与路由器可靠性设计](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/superpowers/specs/2026-12-02-windows-router-reliability-design.md)
- [Avalonia 界面设计映射](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/design/avalonia-mapping.md)
- [路由器部署与监控记录](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/2026-12-02-openwrt-monitoring-deployment.md)
- [OpenClash 代理部署与回滚](https://github.com/LunaRime/CampusNet-Keeper/blob/main/docs/2026-12-02-openclash-deployment.md)

## 许可证

MIT
