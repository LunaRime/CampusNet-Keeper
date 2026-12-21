#include "core/Probe.h"
#include "auth/Detector.h"
#include "core/Encoding.h"
#include "core/Url.h"
#include <cctype>

namespace cnk {

namespace {

// 取 URL 的主机部分（含非默认端口），用于劫持判定的主机比较。
// 归一化保证等价写法不被误判为异主机：
//   - 剥离 userinfo（RFC 3986 中 '@' 不属于 userinfo 字符集，取最后一个即可）
//   - 剥离与 scheme 默认值相同的端口（host 与 host:80 视为同主机）
//   - 主机名统一小写（域名大小写不敏感）
// 含端口比较是刻意的：Portal 与本机同 IP、不同端口时也必须判为异主机。
std::string HostOfImpl(const std::string& url) {
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    size_t start = scheme + 3;
    size_t end = url.find('/', start);
    std::string host = url.substr(start, end == std::string::npos ? std::string::npos
                                                                  : end - start);
    if (host.empty()) return {};

    size_t at = host.rfind('@');
    if (at != std::string::npos) host = host.substr(at + 1);

    std::string scheme_str = url.substr(0, scheme);
    for (char& c : scheme_str) c = (char)std::tolower((unsigned char)c);
    size_t colon = host.rfind(':');
    if (colon != std::string::npos && host.find('[') == std::string::npos) {
        const std::string port = host.substr(colon + 1);
        if ((scheme_str == "http" && port == "80") ||
            (scheme_str == "https" && port == "443"))
            host = host.substr(0, colon);
    }

    for (char& c : host) c = (char)std::tolower((unsigned char)c);
    return host;
}

}  // namespace

std::string HostOf(const std::string& url) { return HostOfImpl(url); }

const char* ProbeFailStageName(ProbeFailStage s) {
    switch (s) {
        case ProbeFailStage::Config:      return "未配置探测地址";
        case ProbeFailStage::UrlParse:    return "探测地址格式错误";
        case ProbeFailStage::DnsResolve:  return "域名解析（DNS）";
        case ProbeFailStage::TcpConnect:  return "TCP 连接";
        case ProbeFailStage::Timeout:     return "请求超时";
        case ProbeFailStage::HttpExchange:return "HTTP 收发";
        case ProbeFailStage::HttpStatus:  return "探测页 HTTP 状态码";
        case ProbeFailStage::BodyVerify:  return "探测页正文校验";
        case ProbeFailStage::None:
        default:                          return "无";
    }
}

namespace {

ProbeFailStage MapHttpFailStage(HttpFailStage s) {
    switch (s) {
        case HttpFailStage::UrlParse:    return ProbeFailStage::UrlParse;
        case HttpFailStage::DnsResolve:  return ProbeFailStage::DnsResolve;
        case HttpFailStage::TcpConnect:  return ProbeFailStage::TcpConnect;
        case HttpFailStage::Timeout:     return ProbeFailStage::Timeout;
        case HttpFailStage::ReceiveBody: return ProbeFailStage::HttpExchange;
        case HttpFailStage::None:
        default:                         return ProbeFailStage::HttpExchange;
    }
}

}  // namespace

ProbeResult ProbeOnce(const Settings& s) {
    // 夹取上限防 int 溢出（UI 可能被填入极大值）；<=0 走 3 秒兜底
    int secs = s.probe_timeout_seconds;
    if (secs <= 0) secs = 3;
    if (secs > 600) secs = 600;
    return ProbeOnceAt(s, s.probe_url, s.probe_expect, secs * 1000);
}

ProbeResult ProbeOnceAt(const Settings& s, const std::string& url,
                        const std::string& expect, int timeout_ms) {
    (void)s;   // 目前只用 url/expect/timeout；保留 Settings 形参以匹配调用契约
    ProbeResult r;
    if (url.empty()) {
        r.state = NetState::Unknown;
        r.message = "未配置探测地址";
        r.fail_stage = ProbeFailStage::Config;
        return r;
    }

    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.timeout_ms = timeout_ms > 0 ? timeout_ms : 3000;
    // 总时限与单步一致：备用地址只拿到剩余预算时，不能被 Http 层的 8 秒兜底拖长
    req.total_timeout_ms = req.timeout_ms;
    req.follow_redirects = false;

    std::string err;
    if (!HttpPerform(req, r.response, err)) {
        r.state = NetState::Offline;
        r.message = "探测失败：" + err;
        r.fail_stage = MapHttpFailStage(r.response.fail_stage);
        return r;
    }

    const int status = r.response.status;

    if (status == 204) {
        r.state = NetState::Online;
        r.message = "HTTP 204";
        return r;
    }

    if (status >= 300 && status < 400) {
        // Location 可能是**相对路径**（真实 Portal 常用 `/portal/login` 这种形式），
        // 必须先解析成绝对地址再比主机。否则相对跳转会让 HostOf 返回空，
        // 落进下面的分支判成 Offline —— 结果是永不触发登录、每轮空转重探，
        // 「劫持检测 → 自动登录」整链静默失效。
        const std::string loc_abs = ResolveUrl(r.response.location, url);
        const std::string loc_host = HostOf(loc_abs);
        const std::string probe_host = HostOf(url);

        if (!loc_host.empty() && loc_host != probe_host) {
            r.state = NetState::PortalDetected;
            r.message = "被重定向到 " + loc_abs;
            return r;
        }
        // 同主机重定向：能收到重定向本身就说明目标服务可达，网络是通的
        // （Portal 劫持的典型形态是重定向到内网 Portal 地址，即不同主机）。
        r.state = NetState::Online;
        r.message = r.response.location.empty()
            ? "3xx 无 Location 头，按可达处理"
            : "重定向但目标主机相同，判定为在线：" + loc_abs;
        return r;
    }

    if (status == 200) {
        const std::string body = DecodeBody(r.response);
        const bool has_expect = !expect.empty() &&
                                body.find(expect) != std::string::npos;
        const bool too_long = body.size() > 8192;
        if (has_expect && !too_long) {
            r.state = NetState::Online;
            r.message = "正文匹配预期标识";
            return r;
        }

        // 200 正文不符时，只有**正文指纹**能证明这是明确门户。
        // 不能拿 Server 头/URL 当证据：同一台服务器返回的普通错误页也可能带
        // DrcomServer 头，旧逻辑就是这样把「普通 200 错误页」当成门户，从而
        // 不再尝试备用地址、还可能拿账号去撞登录。
        if (BodyHasPortalFingerprint(r.response)) {
            r.state = NetState::PortalDetected;
            r.message = too_long ? "正文超长但含门户指纹，判为明确门户"
                                 : "正文不含预期标识但含门户指纹，判为明确门户";
            return r;
        }

        r.state = NetState::BodyMismatch;
        r.fail_stage = ProbeFailStage::BodyVerify;
        r.message = has_expect
            ? "正文长度异常（" + std::to_string(body.size()) +
                  " 字节）且未识别出门户指纹，不按门户处理"
            : "正文不含预期标识且未识别出门户指纹，不按门户处理";
        return r;
    }

    // 4xx/5xx：服务器有响应，但既不是探测页，也不是 Portal 劫持的特征
    //（本网真实劫持是裸 302 到异主机 / 200 篡改正文）。判 PortalDetected 会让
    // 守护每轮拿账号去撞登录——2026-11-15 真机连续 404 触发了 24 次无效登录，
    // 且 404 页没有门户特征，厂商识别还退化成 unknown。判离线走快速重探，
    // 等真正的 302 出现再触发认证。
    r.state = NetState::Offline;
    r.fail_stage = ProbeFailStage::HttpStatus;
    r.message = "HTTP " + std::to_string(status) + "（非门户劫持，暂不触发登录）";
    return r;
}

InternetCheckResult CheckInternetReachability() {
    static const struct {
        const char* url;
        const char* name;
    } kTargets[] = {
        {"http://connect.rom.miui.com/generate_204", "小米 generate_204"},
        {"http://www.baidu.com/robots.txt", "百度 robots.txt"},
    };
    InternetCheckResult out;
    bool got_response = false;
    std::string evidence;
    auto note = [&evidence](const std::string& s) {
        if (!evidence.empty()) evidence += "；";
        evidence += s;
    };
    for (const auto& t : kTargets) {
        HttpRequest req;
        req.url = t.url;
        req.method = "GET";
        req.timeout_ms = 5000;
        req.follow_redirects = false;
        HttpResponse resp;
        std::string err;
        if (!HttpPerform(req, resp, err)) {
            note(std::string(t.name) + " 请求失败（" + err + "）");
            continue;  // 目标不可达，试下一个
        }
        got_response = true;
        if (resp.status == 204 ||
            (resp.status == 200 && resp.body.find("User-agent") != std::string::npos)) {
            out.verdict = 1;
            out.detail = std::string(t.name) + " 可达（HTTP " + std::to_string(resp.status) + "）";
            return out;
        }
        // 有响应但内容不对 → 多半被劫持到门户页，明确不通（继续试下一个，可能两个都这样）
        note(std::string(t.name) + " 返回 HTTP " + std::to_string(resp.status) +
             "（内容不符合预期，疑似被劫持）");
    }
    // 有响应但都不对 = 确定出不去（判僵尸）；一个都没搭上 = 判不出来（目标可能被墙）
    out.verdict = got_response ? 0 : -1;
    out.detail = evidence;
    return out;
}

int CanReachInternet() { return CheckInternetReachability().verdict; }

}  // namespace cnk
