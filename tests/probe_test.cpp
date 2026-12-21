#include "doctest.h"
#include "core/Probe.h"
#include "sim/SimServer.h"

namespace {
cnk::Settings MakeSettings(const std::string& url, const std::string& expect) {
    cnk::Settings s;
    s.probe_url = url;
    s.probe_expect = expect;
    s.probe_timeout_seconds = 2;
    return s;
}
}

TEST_CASE("登录后复探：轮询到在线即停，且有尝试次数上界") {
    // 2026-10-16 真机实测：登录接口已返回成功，但紧跟着的单次复探得到「仍不在线」
    //（AC 数据面放行滞后数秒），稍后探测才是 Online。复探必须轮询，不能探一次就下结论。
    int calls = 0;
    auto flaky = [&calls] {
        ++calls;
        cnk::ProbeResult r;
        r.state = calls < 3 ? cnk::NetState::PortalDetected : cnk::NetState::Online;
        return r;
    };
    auto r = cnk::ProbeUntilOnline(flaky, 5, 0);
    CHECK(r.state == cnk::NetState::Online);
    CHECK(calls == 3);  // 第 3 次成功即停，不浪费探测

    // 一直不在线时必须收敛：次数用尽后返回最后一次结果（含 message，便于如实报告原因）
    calls = 0;
    auto always_hijacked = [&calls] {
        ++calls;
        cnk::ProbeResult r;
        r.state = cnk::NetState::PortalDetected;
        r.message = "被重定向到 http://portal/a79.htm";
        return r;
    };
    auto r2 = cnk::ProbeUntilOnline(always_hijacked, 4, 0);
    CHECK(r2.state == cnk::NetState::PortalDetected);
    CHECK(calls == 4);
    CHECK(r2.message.find("重定向") != std::string::npos);

    // 次数参数的下界保护：给 0 也至少探一次
    calls = 0;
    auto once = [&calls] { ++calls; return cnk::ProbeResult{}; };
    (void)cnk::ProbeUntilOnline(once, 0, 0);
    CHECK(calls == 1);
}

TEST_CASE("决策前探测：只有「离线」才重试，被劫持与在线都是确定结论") {
    // 2026-10-16 真机实测：会话正常时也曾单次探测超时得 Offline，紧跟其后的探测即
    // Online。若据此判定离线，--test-login 会走成「厂商 unknown → GenericFormAuth
    // 尚未实现」的死路。故决策前的探测对 Offline 重试；而拿到 302/门户页说明链路是
    // 通的（PortalDetected 是确定结论），应立即返回，别白白等。
    int calls = 0;
    auto offline_then_online = [&calls] {
        ++calls;
        cnk::ProbeResult r;
        r.state = calls < 2 ? cnk::NetState::Offline : cnk::NetState::Online;
        return r;
    };
    auto r = cnk::ProbeUntilDecided(offline_then_online, 3, 0);
    CHECK(r.state == cnk::NetState::Online);
    CHECK(calls == 2);

    // 被劫持：确定结论，一次即返回（否则每个注销窗口都要白等重试）
    calls = 0;
    auto hijacked = [&calls] {
        ++calls;
        cnk::ProbeResult r;
        r.state = cnk::NetState::PortalDetected;
        return r;
    };
    auto r2 = cnk::ProbeUntilDecided(hijacked, 3, 0);
    CHECK(r2.state == cnk::NetState::PortalDetected);
    CHECK(calls == 1);

    // 一直离线：重试到上界后如实返回离线
    calls = 0;
    auto always_offline = [&calls] {
        ++calls;
        cnk::ProbeResult r;
        r.state = cnk::NetState::Offline;
        r.message = "连接或发送超时";
        return r;
    };
    auto r3 = cnk::ProbeUntilDecided(always_offline, 3, 0);
    CHECK(r3.state == cnk::NetState::Offline);
    CHECK(calls == 3);
}

TEST_CASE("返回 200 且正文匹配时判定为在线") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::Online);
    srv.Stop();
}

TEST_CASE("204 判定为在线") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    auto s = MakeSettings(srv.BaseUrl() + "/generate_204", "");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::Online);
    srv.Stop();
}

TEST_CASE("含预期标识但正文超长且无门户指纹时判正文不符") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    auto s = MakeSettings(srv.BaseUrl() + "/big_ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    // 只是「长度异常」，正文没有门户指纹：不能当明确门户，应允许尝试备用。
    CHECK(r.state == cnk::NetState::BodyMismatch);
    CHECK(r.fail_stage == cnk::ProbeFailStage::BodyVerify);
    srv.Stop();
}

TEST_CASE("4xx/5xx 不判门户劫持，避免拿账号反复撞登录") {
    // 2026-11-15 真机：门户连回 HTTP 404，旧逻辑把 4xx 一律判 PortalDetected，
    // 于是每轮都去登录，8 分钟 24 次；且 404 页没有门户特征，厂商识别退化成 unknown。
    // 真实劫持是裸 302 到异主机或 200 篡改正文，404 不是。
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    auto s = MakeSettings(srv.BaseUrl() + "/nonexistent", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::Offline);
    CHECK(r.message.find("404") != std::string::npos);
    CHECK(r.fail_stage == cnk::ProbeFailStage::HttpStatus);
    srv.Stop();
}

TEST_CASE("正文不匹配但含门户指纹时判为明确门户") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    // 门户首页带 Dr.COM 指纹：这是明确门户，不是普通错误页。
    auto s = MakeSettings(srv.BaseUrl() + "/", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::PortalDetected);
    srv.Stop();
}

TEST_CASE("普通 200 错误页（无门户指纹）判正文不符，不判门户") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    // /ncsi.txt 是 200 正常页，但期望的标识不在正文里；它没有任何门户指纹。
    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "definitely-not-there");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::BodyMismatch);
    CHECK(r.state != cnk::NetState::PortalDetected);
    srv.Stop();
}

TEST_CASE("连接失败时判定为离线，且失败环节标为 TCP 连接") {
    auto s = MakeSettings("http://127.0.0.1:1/ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::Offline);
    CHECK(r.message.size() > 0);
    CHECK(r.fail_stage == cnk::ProbeFailStage::TcpConnect);
}

TEST_CASE("超时判定为离线") {
    cnk::SimServer srv;
    cnk::SimOptions o;
    o.fail_mode = 2;
    std::string err;
    REQUIRE(srv.Start(o, err));

    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
    s.probe_timeout_seconds = 1;
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::Offline);
    srv.Stop();
}

TEST_CASE("未配置预期标识：含门户指纹判明确门户，普通页判正文不符") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    // 门户首页（带 Dr.COM 指纹）即使没有 expect 也是明确门户
    auto s = MakeSettings(srv.BaseUrl() + "/", "");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::PortalDetected);

    // 普通 200 页没有 expect 可匹配、也没有门户指纹 → 正文不符，不是门户
    auto s2 = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "");
    auto r2 = cnk::ProbeOnce(s2);
    CHECK(r2.state == cnk::NetState::BodyMismatch);
    srv.Stop();
}

TEST_CASE("绝对地址的异主机 Location 判定为劫持") {
    cnk::SimServer srv;
    cnk::SimOptions o;
    o.fail_mode = 3;                                   // 302
    o.redirect_location = "http://portal.example.com/login";
    std::string err;
    REQUIRE(srv.Start(o, err));

    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::PortalDetected);
    srv.Stop();
}

TEST_CASE("相对路径的 Location 解析后判在线，绝不能是 Offline") {
    // 真实 Portal 常用相对跳转。若未先解析成绝对地址，HostOf 会返回空，
    // 漏判劫持/在线，还会导致永不触发登录、每轮空转重探。
    // 此处的相对跳转经 ResolveUrl 解析后与探测目标同主机 → 判在线。
    cnk::SimServer srv;
    cnk::SimOptions o;
    o.fail_mode = 3;
    o.redirect_location = "/portal/login";             // 相对路径
    std::string err;
    REQUIRE(srv.Start(o, err));

    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state != cnk::NetState::Offline);          // 关键：绝不能是 Offline
    CHECK(r.state == cnk::NetState::Online);           // 解析后主机与探测目标相同，判在线
    srv.Stop();
}

TEST_CASE("绝对 Location 同 IP 不同端口按异主机判劫持") {
    // HostOf 比较包含端口：Location 指向 127.0.0.1:1，而探测目标是
    // 127.0.0.1:<srv 端口>，端口不同 → 判劫持（绝非 Offline）。
    // 真实场景中 Portal 与本机同网段不同端口时依赖该区分。
    cnk::SimServer srv;
    cnk::SimOptions o;
    o.fail_mode = 3;
    o.redirect_location = "http://127.0.0.1:1/other";
    std::string err;
    REQUIRE(srv.Start(o, err));

    auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
    auto r = cnk::ProbeOnce(s);
    CHECK(r.state == cnk::NetState::PortalDetected);
    CHECK(r.state != cnk::NetState::Offline);
    srv.Stop();
}

TEST_CASE("协议相对与大写 scheme 的 Location 判为劫持") {
    // Location 头可能用 //host/path（协议相对）或大写 scheme 写的绝对地址——
    // 两种情况都必须识别为异主机，否则劫持会被静默误判为在线
    {
        cnk::SimServer srv;
        cnk::SimOptions o;
        o.fail_mode = 3;
        o.redirect_location = "//evil.example/x";
        std::string err;
        REQUIRE(srv.Start(o, err));
        auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
        auto r = cnk::ProbeOnce(s);
        CHECK(r.state == cnk::NetState::PortalDetected);
        srv.Stop();
    }
    {
        cnk::SimServer srv;
        cnk::SimOptions o;
        o.fail_mode = 3;
        o.redirect_location = "HTTP://EVIL.EXAMPLE/x";
        std::string err;
        REQUIRE(srv.Start(o, err));
        auto s = MakeSettings(srv.BaseUrl() + "/ncsi.txt", "Microsoft NCSI");
        auto r = cnk::ProbeOnce(s);
        CHECK(r.state == cnk::NetState::PortalDetected);
        srv.Stop();
    }
}
