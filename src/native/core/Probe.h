#pragma once
#include <string>
#include <chrono>
#include <thread>
#include "core/Http.h"
#include "store/Config.h"

namespace cnk {

// BodyMismatch 专门表示「HTTP 200 但正文既不含预期标识、也不含门户指纹」：
// 它不是明确的门户证据，不能触发登录，也不能阻止尝试备用地址。
enum class NetState { Unknown, Online, PortalDetected, Offline, BodyMismatch };

// 探测失败发生在哪一段：日志里的「失败环节」与界面诊断都据此给出确定说法，
// 不再让人从 message 文本里猜是 DNS、TCP、超时还是 HTTP 状态码。
enum class ProbeFailStage {
    None,
    Config,      // 没有配置探测地址
    UrlParse,    // 探测地址格式不合法
    DnsResolve,  // 域名解析失败
    TcpConnect,  // 连不上目标端口（拒绝/不可达）
    Timeout,     // 连接/发送/接收超时
    HttpExchange,// HTTP 收发失败
    HttpStatus,  // 收到响应但状态码不是 204 且非劫持
    BodyVerify,  // 200 但正文不含预期标识且无门户指纹
};

// 中文环节名（日志/诊断直接用）。
const char* ProbeFailStageName(ProbeFailStage stage);

struct ProbeResult {
    NetState state = NetState::Unknown;
    HttpResponse response;
    std::string message;
    ProbeFailStage fail_stage = ProbeFailStage::None;
};

// 执行一次探测并按 spec §6.1 的规则判定网络状态。
// 请求带 Cache-Control: no-cache（Http 层统一附加）；不跟随重定向——
// 3xx 的 Location 是判定劫持的关键证据。
ProbeResult ProbeOnce(const Settings& s);

// 同上，但**指定**请求地址、期望标识与超时。
// 存在的理由（W5）：带回退的探测要打备用地址，而备用的 expect 与主地址不同
// （如 firefox 的 "success" vs hicloud 的 204）。更关键的是 3xx 的相对 Location
// 必须按**实际请求的 URL** 解析 —— 用配置里的主地址去解析备用地址的跳转，
// 会把同主机跳转误判成异主机（或反过来）。
ProbeResult ProbeOnceAt(const Settings& s, const std::string& url,
                        const std::string& expect, int timeout_ms);

// 取 URL 的主机部分（含非默认端口，已归一化：去 userinfo、去默认端口、小写）。
// 劫持判定与"备必须是独立域名"的检查共用同一口径。
std::string HostOf(const std::string& url);

// 第三层验证：真的能出网吗？（对应 router 端 can_reach_internet）
//   1  = 能出网（generate_204 回 204，或百度 robots.txt 回 200 且含 User-agent）
//   0  = 明确不能（有响应但内容不对 → 疑似被劫持/僵尸会话，转发面已废）
//  -1  = 判不出来（目标全不可达，别据此判离线）
// 存在的理由：探测页 200+"Success" 不证明能出网——DNS 被劫持时探测页照样 200，
// 而实际打不开任何网页（2026-10-30 实测僵尸会话持续 9 小时无人察觉，就是缺这层）。
struct InternetCheckResult {
    int verdict = -1;
    // verdict 判出来时说明每个目标看到了什么（哪个回 204/200、哪个被劫持或无响应）。
    // 进日志的「失败环节」/失败信息，绝不含凭据（目标都是固定公开地址）。
    std::string detail;
};

InternetCheckResult CheckInternetReachability();
int CanReachInternet();

// 通用轮询：每轮调用 probe()，一旦 stop(r) 为真立即返回；否则等待 delay_ms 后重试，
// 用尽 attempts 次后返回最后一次结果（含 message，便于如实报告原因）。
//
// 存在的理由（2026-10-16 真机实测）：本部署的网络判定有两处「单次探测不可信」——
//   ① 登录接口返回成功后，AC 数据面放行有秒级延迟 → 紧跟登录的复探误报「仍不在线」；
//   ② 会话正常时也曾出现单次探测超时（错误码 12002），紧随其后的探测即 Online。
// 故「等在线」与「决策前探测」都需要轮询，但停止条件不同，见下面两个包装。
//
// attempts < 1 视为 1；delay_ms <= 0 表示不等待（测试用）。
template <typename ProbeFn, typename StopFn>
ProbeResult ProbePoll(const ProbeFn& probe, const StopFn& stop, int attempts, int delay_ms) {
    if (attempts < 1) attempts = 1;
    ProbeResult last;
    for (int i = 0; i < attempts; ++i) {
        last = probe();
        if (stop(last)) return last;
        if (i + 1 < attempts && delay_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return last;
}

// 登录成功后的复探：等 AC 数据面真正放行，故轮询到「在线」为止。
template <typename ProbeFn>
ProbeResult ProbeUntilOnline(const ProbeFn& probe, int attempts, int delay_ms) {
    return ProbePoll(
        probe, [](const ProbeResult& r) { return r.state == NetState::Online; }, attempts,
        delay_ms);
}

// 决策前的探测（是否要登录）：只有「离线」是模糊态——它可能只是一次超时——才重试；
// Online / PortalDetected / BodyMismatch / Unknown 都是确定结论，立即返回。
template <typename ProbeFn>
ProbeResult ProbeUntilDecided(const ProbeFn& probe, int attempts, int delay_ms) {
    return ProbePoll(
        probe, [](const ProbeResult& r) { return r.state != NetState::Offline; }, attempts,
        delay_ms);
}

}  // namespace cnk
