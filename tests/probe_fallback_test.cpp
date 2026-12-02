#include "doctest.h"
#include "core/ProbePlan.h"
#include "core/Scheduler.h"
#include "ipc/DaemonCommands.h"
#include "sim/SimServer.h"
#include "store/Config.h"
#include "json.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

// ⚠ 这里刻意用**同一个模拟器**的主备地址：
//   · "备用必须异域"是 PickFallbackTarget() 的职责，由下面的纯逻辑用例覆盖；
//   · 本条文件要验的是"主不可用时怎么走"（是否回退、耗时、日志、状态）。
//   SimServer 只监听 IPv4，用 localhost 会因解析到 ::1 而连不上，那是测试环境噪声。
std::string AltUrl(const std::string& base) { return base; }

cnk::AppConfig MakeCfg(const std::string& base, const std::string& probe_path) {
    cnk::AppConfig cfg;
    cfg.settings.probe_url = base + probe_path;
    cfg.settings.probe_expect = "";
    cfg.settings.probe_timeout_seconds = 2;
    cfg.settings.probe_interval_seconds = 3600;
    cnk::Profile p;
    p.name = "默认";
    p.auth_url = base + "/";
    p.username = "u";
    p.password = "p";
    p.vendor = "drcom";
    p.isp.preset = "campus";
    cfg.profiles.push_back(p);
    cfg.active_profile = "默认";
    return cfg;
}

// ---- 后台探测（P1）测试辅助：开始 → 轮询，全部走真正的命令处理器 ----

nlohmann::json StartProbeJob(const std::string& conf, cnk::Scheduler& sch,
                             const std::string& args_json) {
    cnk::IpcRequest req;
    req.id = 101;
    req.cmd = "probe_target_async";
    req.args_json = args_json;
    const auto resp = cnk::HandleDaemonCommandAt(req, sch, conf);
    if (!resp.ok) return nlohmann::json{{"error", resp.error}};
    return nlohmann::json::parse(resp.data_json);
}

nlohmann::json PollProbeJob(const std::string& conf, cnk::Scheduler& sch, long long job) {
    cnk::IpcRequest req;
    req.id = 102;
    req.cmd = "probe_target_result";
    req.args_json = std::string("{\"job\":") + std::to_string(job) + "}";
    const auto resp = cnk::HandleDaemonCommandAt(req, sch, conf);
    if (!resp.ok) return nlohmann::json{{"error", resp.error}};
    return nlohmann::json::parse(resp.data_json);
}

nlohmann::json WaitProbeJob(const std::string& conf, cnk::Scheduler& sch, long long job,
                            int timeout_ms = 20000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        nlohmann::json j = PollProbeJob(conf, sch, job);
        if (j.contains("error")) return j;
        if (j.contains("running") && j["running"].is_boolean() && !j["running"].get<bool>())
            return j;
    }
    return nlohmann::json{{"error", "等待探测结果超时"}};
}

std::string ReadAllBytes(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("备用地址本身可达（否则后面的回退断言会失真）") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_timeout_seconds = 2;
    const auto po = cnk::ProbeSingle(s, AltUrl(srv.BaseUrl()) + "/generate_204", "");
    INFO("备用地址探测结果：" << po.result.message << "（status="
                              << po.result.response.status << "）");
    CHECK(po.result.state == cnk::NetState::Online);
    srv.Stop();
}

TEST_CASE("主地址 404、备用 204：同一轮切备用并判在线") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = srv.BaseUrl() + "/no-such-path";   // 明确不是门户的 404
    s.probe_expect = "";
    s.probe_timeout_seconds = 3;

    const cnk::ProbeTarget fb{AltUrl(srv.BaseUrl()) + "/generate_204", ""};
    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(s, st, fb);

    CHECK(po.used_fallback);
    CHECK(po.result.state == cnk::NetState::Online);
    REQUIRE(po.attempts.size() == 2);
    CHECK_FALSE(po.attempts[0].fallback);
    CHECK(po.attempts[0].result.response.status == 404);
    CHECK(po.attempts[1].fallback);
    CHECK(po.attempts[1].result.response.status == 204);
    CHECK(po.total_ms < 3000);      // 整轮不超预算
    CHECK(st.sticky);               // 备用可用 → 暂时沿用
    // 只探测：配置根本没被写
    CHECK(s.probe_url.find("no-such-path") != std::string::npos);
    srv.Stop();
}

TEST_CASE("主地址 DNS 失败、备用 204：切备用") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = "http://no-such-host.invalid/x";   // DNS 直接失败
    s.probe_expect = "";
    s.probe_timeout_seconds = 2;

    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(
        s, st, {AltUrl(srv.BaseUrl()) + "/generate_204", ""});

    CHECK(po.used_fallback);
    CHECK(po.result.state == cnk::NetState::Online);
    CHECK(po.attempts.size() == 2);
    srv.Stop();
}

TEST_CASE("主地址超时后立即探测可用的本地备用地址") {
    cnk::SimServer slow;
    cnk::SimServer healthy;
    std::string err;
    cnk::SimOptions hang;
    hang.fail_mode = 2;
    REQUIRE(slow.Start(hang, err));
    REQUIRE(healthy.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = slow.BaseUrl() + "/generate_204";
    s.probe_expect = "";
    s.probe_timeout_seconds = 1;

    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(
        s, st, {AltUrl(healthy.BaseUrl()) + "/generate_204", ""});

    CHECK(po.used_fallback);
    CHECK(po.result.state == cnk::NetState::Online);
    // WinHTTP 的单步超时粒度可能超过配置的 1s；只约束备用启动后的额外耗时，
    // 避免把外部网络和代理的等待时间当成回退逻辑的性能。
    REQUIRE(po.attempts.size() == 2);
    INFO("主 " << po.attempts[0].elapsed_ms << "ms，备用 "
               << po.attempts[1].elapsed_ms << "ms，整轮 " << po.total_ms << "ms");
    CHECK(po.attempts[0].result.state == cnk::NetState::Offline);
    CHECK(po.attempts[1].elapsed_ms < 1000);   // 备用没被主地址的超时拖慢
    CHECK(po.total_ms < po.attempts[0].elapsed_ms + 1500);
    slow.Stop();
    healthy.Stop();
}

TEST_CASE("主地址 200 普通错误页、备用 204：判正文不符并切备用") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = srv.BaseUrl() + "/big_ncsi.txt";   // 200，但正文超长且无门户指纹
    s.probe_expect = "Microsoft NCSI";
    s.probe_timeout_seconds = 2;

    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(
        s, st, {srv.BaseUrl() + "/generate_204", ""});

    CHECK(po.used_fallback);
    CHECK(po.result.state == cnk::NetState::Online);
    REQUIRE(po.attempts.size() == 2);
    CHECK(po.attempts[0].result.state == cnk::NetState::BodyMismatch);
    CHECK(po.attempts[1].result.state == cnk::NetState::Online);
    CHECK(st.sticky);
    srv.Stop();
}

TEST_CASE("主地址给出明确门户证据时，不拿备用把它覆盖成在线") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));   // session_active=false：/sim_probe 返回门户页

    cnk::Settings s;
    s.probe_url = srv.BaseUrl() + "/sim_probe";    // 200 但不含预期标识 → 明确判门户
    s.probe_expect = "Microsoft NCSI";
    s.probe_timeout_seconds = 2;

    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(
        s, st, {AltUrl(srv.BaseUrl()) + "/generate_204", ""});

    CHECK(po.result.state == cnk::NetState::PortalDetected);
    CHECK_FALSE(po.used_fallback);
    CHECK(po.attempts.size() == 1);   // 根本没去碰备用
    CHECK_FALSE(st.sticky);
    srv.Stop();
}

TEST_CASE("所有探测目标都不可用时，错误信息要能区分出来") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = srv.BaseUrl() + "/no-such-a";
    s.probe_expect = "";
    s.probe_timeout_seconds = 2;

    cnk::FallbackState st;
    const auto po = cnk::ProbeWithFallbackUsing(
        s, st, {AltUrl(srv.BaseUrl()) + "/no-such-b", ""});

    CHECK(po.all_failed);
    CHECK_FALSE(po.used_fallback);
    CHECK(po.result.state == cnk::NetState::Offline);
    CHECK(po.result.message.find("所有探测目标均不可用") != std::string::npos);
    CHECK(po.attempts.size() == 2);
    srv.Stop();
}

TEST_CASE("备用可用后暂时沿用，不再每轮先等主地址超时") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Settings s;
    s.probe_url = srv.BaseUrl() + "/no-such-path";
    s.probe_expect = "";
    s.probe_timeout_seconds = 2;
    const cnk::ProbeTarget fb{AltUrl(srv.BaseUrl()) + "/generate_204", ""};

    cnk::FallbackState st;
    const auto first = cnk::ProbeWithFallbackUsing(s, st, fb);
    REQUIRE(first.used_fallback);
    REQUIRE(st.sticky);

    // 第二轮：直接打备用，attempts 只有一条
    const auto second = cnk::ProbeWithFallbackUsing(s, st, fb);
    CHECK(second.used_fallback);
    REQUIRE(second.attempts.size() == 1);
    CHECK(second.attempts[0].fallback);
    CHECK(second.attempts[0].url.find("/generate_204") != std::string::npos);

    // 到期后（把到期时间拨到过去）必须回试主地址
    st.retry_primary_at = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    const auto third = cnk::ProbeWithFallbackUsing(s, st, fb);
    REQUIRE(third.attempts.size() >= 1);
    CHECK_FALSE(third.attempts[0].fallback);   // 先试主
    CHECK(third.used_fallback);                // 主仍坏 → 又回备用
    srv.Stop();
}

TEST_CASE("内置备用必须与主地址异域（同域等于把同一份证据打两遍）") {
    const auto a = cnk::PickFallbackTarget("http://detectportal.firefox.com/success.txt");
    CHECK_FALSE(a.url.empty());
    CHECK(cnk::HostOf(a.url) != "detectportal.firefox.com");

    const auto b =
        cnk::PickFallbackTarget("http://connectivitycheck.platform.hicloud.com/generate_204");
    CHECK_FALSE(b.url.empty());
    CHECK(cnk::HostOf(b.url) != "connectivitycheck.platform.hicloud.com");

    // HostOf 归一化：默认端口与大小写不影响比较，异主机必须判异
    CHECK(cnk::HostOf("http://Example.COM/x") == "example.com");
    CHECK(cnk::HostOf("http://example.com:80/x") == "example.com");
    CHECK(cnk::HostOf("http://127.0.0.1:8080/x") != cnk::HostOf("http://localhost:8080/x"));
}

TEST_CASE("探测全部失败不触发登录，get_status 能看出走了备用") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    cnk::Scheduler sch(MakeCfg(srv.BaseUrl(), "/no-such-path"));
    sch.SetFallbackOverride({AltUrl(srv.BaseUrl()) + "/generate_204", ""});
    sch.ForceReconnect();
    sch.Tick();

    // 仅仅探测失败/回退，绝不发起认证（2026-11-15 真机 24 次无效登录的教训）
    CHECK(srv.LoginCount() == 0);

    cnk::IpcRequest req;
    req.id = 1;
    req.cmd = "get_status";
    const nlohmann::json j = nlohmann::json::parse(
        cnk::HandleDaemonCommand(req, sch).data_json);
    CHECK(j["probe_fallback"] == true);
    CHECK(j["probe_url"].get<std::string>().find("/generate_204") != std::string::npos);
    srv.Stop();
}

TEST_CASE("测试探测地址命令：只探测、不认证、不改守护的回退状态") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    // 用临时配置，避免读写用户真实配置
    const auto conf = std::filesystem::temp_directory_path() / "cnk_test_probe_target.json";
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), MakeCfg(srv.BaseUrl(), "/no-such-path"), err));

    cnk::Scheduler sch(MakeCfg(srv.BaseUrl(), "/no-such-path"));
    sch.SetFallbackOverride({AltUrl(srv.BaseUrl()) + "/generate_204", ""});

    cnk::IpcRequest req;
    req.id = 2;
    req.cmd = "probe_target";
    req.args_json = "{}";
    const auto resp = cnk::HandleDaemonCommandAt(req, sch, conf.u8string());
    REQUIRE(resp.ok);

    const nlohmann::json j = nlohmann::json::parse(resp.data_json);
    CHECK(j.contains("url"));
    CHECK(j.contains("elapsed_ms"));
    CHECK(j.contains("state"));
    CHECK(j["used_fallback"] == true);   // 主 404 → 备用 204
    CHECK(j["state"] == "online");
    CHECK(j["elapsed_ms"].get<int>() >= 0);

    // 只探测：没有登录过
    CHECK(srv.LoginCount() == 0);

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    srv.Stop();
}

TEST_CASE("指定 URL 测试时不自动回退（用户测的就是这个地址）") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    const auto conf = std::filesystem::temp_directory_path() / "cnk_test_probe_url.json";
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), MakeCfg(srv.BaseUrl(), "/no-such-path"), err));

    cnk::Scheduler sch(MakeCfg(srv.BaseUrl(), "/no-such-path"));
    sch.SetFallbackOverride({AltUrl(srv.BaseUrl()) + "/generate_204", ""});

    cnk::IpcRequest req;
    req.id = 3;
    req.cmd = "probe_target";
    req.args_json = std::string("{\"url\":\"") + srv.BaseUrl() + "/generate_204\"}";
    const auto resp = cnk::HandleDaemonCommandAt(req, sch, conf.u8string());
    REQUIRE(resp.ok);

    const nlohmann::json j = nlohmann::json::parse(resp.data_json);
    CHECK(j["state"] == "online");
    CHECK(j["used_fallback"] == false);   // 指定了地址就不该换
    CHECK(j["url"] == srv.BaseUrl() + "/generate_204");

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    srv.Stop();
}

TEST_CASE("修改主探测地址后下一轮先测新主地址（清空备用沿用）") {
    cnk::SimServer srv;
    cnk::SimOptions sim;
    sim.session_active = true;   // 否则 AC 复核会把「探测页可通」降级成离线
    std::string err;
    REQUIRE(srv.Start(sim, err));

    const auto conf = std::filesystem::temp_directory_path() /
                      "cnk_test_probe_cfg_reset.json";
    cnk::AppConfig cfg = MakeCfg(srv.BaseUrl(), "/big_ncsi.txt");
    cfg.settings.probe_expect = "Microsoft NCSI";
    cfg.settings.probe_timeout_seconds = 2;
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), cfg, err));

    cnk::Scheduler sch(cfg);
    sch.SetFallbackOverride({srv.BaseUrl() + "/generate_204", ""});

    // 第一轮：主地址 200 正文不符 → 切备用，进入「暂时沿用备用」。
    sch.Tick();
    cnk::IpcRequest st;
    st.id = 301;
    st.cmd = "get_status";
    const auto before = nlohmann::json::parse(
        cnk::HandleDaemonCommand(st, sch).data_json);
    REQUIRE(before["probe_fallback"] == true);

    // 改主地址（未重启）：下一轮必须从新主地址开始，而不是继续沿用旧备用。
    cnk::AppConfig next = cfg;
    next.settings.probe_url = srv.BaseUrl() + "/generate_204";
    next.settings.probe_expect = "";
    sch.SetConfig(next);
    sch.Tick();

    st.id = 302;
    const auto after = nlohmann::json::parse(
        cnk::HandleDaemonCommand(st, sch).data_json);
    CHECK(after["probe_url"] == next.settings.probe_url);
    CHECK(after["probe_fallback"] == false);
    CHECK(sch.State() == cnk::RunState::Online);

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    srv.Stop();
}

TEST_CASE("后台探测：未保存的新地址被真正请求，且不保存/不认证") {
    cnk::SimServer srv;
    std::string err;
    REQUIRE(srv.Start(cnk::SimOptions{}, err));

    // 已保存的主地址是一个必然失败的 404；如果后台仍读配置，结果会是 offline。
    const auto conf = std::filesystem::temp_directory_path() /
                      "cnk_test_probe_async_unsaved.json";
    const cnk::AppConfig saved = MakeCfg(srv.BaseUrl(), "/no-such-path");
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), saved, err));
    const std::string before = ReadAllBytes(conf);

    cnk::Scheduler sch(saved);
    const std::string input_url = srv.BaseUrl() + "/generate_204";
    const nlohmann::json start = StartProbeJob(
        conf.u8string(), sch, std::string("{\"url\":\"") + input_url + "\"}");
    REQUIRE_FALSE(start.contains("error"));
    REQUIRE(start["job"].is_number_integer());

    const nlohmann::json done =
        WaitProbeJob(conf.u8string(), sch, start["job"].get<long long>());
    REQUIRE_FALSE(done.contains("error"));
    REQUIRE(done["ok"] == true);

    const auto& data = done["data"];
    CHECK(data["url"] == input_url);
    CHECK(data["state"] == "online");
    CHECK(data["used_fallback"] == false);   // 指定地址就不能换目标

    // 只探测：配置字节不变、没有发起登录
    CHECK(ReadAllBytes(conf) == before);
    CHECK(srv.LoginCount() == 0);

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    srv.Stop();
}

TEST_CASE("后台探测：主地址超时后仍能拿到备用结果") {
    // 主地址用本地「挂起」模拟器（10 秒不回包），比 TEST-NET-1 更确定：
    // 有些环境对 192.0.2.1 立刻 unreachable，就不是在验「超时后回退」了。
    cnk::SimServer primary;
    cnk::SimServer fallback;
    std::string err;
    cnk::SimOptions hang;
    hang.fail_mode = 2;
    REQUIRE(primary.Start(hang, err));
    REQUIRE(fallback.Start(cnk::SimOptions{}, err));

    const auto conf = std::filesystem::temp_directory_path() /
                      "cnk_test_probe_async_fallback.json";
    cnk::AppConfig cfg = MakeCfg(primary.BaseUrl(), "/generate_204");
    cfg.settings.probe_timeout_seconds = 1;
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), cfg, err));

    cnk::Scheduler sch(cfg);
    sch.SetFallbackOverride({fallback.BaseUrl() + "/generate_204", ""});

    const nlohmann::json start = StartProbeJob(
        conf.u8string(), sch,
        std::string("{\"saved\":true,\"url\":\"") + fallback.BaseUrl() + "/generate_204\"}");
    REQUIRE_FALSE(start.contains("error"));
    REQUIRE(start["job"].is_number_integer());

    const nlohmann::json done =
        WaitProbeJob(conf.u8string(), sch, start["job"].get<long long>());
    REQUIRE_FALSE(done.contains("error"));
    REQUIRE(done["ok"] == true);

    const auto& data = done["data"];
    CHECK(data["used_fallback"] == true);
    CHECK(data["state"] == "online");
    REQUIRE(data["attempts"].size() == 2);
    CHECK(data["attempts"][0]["fallback"] == false);
    CHECK(data["attempts"][0]["url"] == primary.BaseUrl() + "/generate_204");  // 已保存主地址
    CHECK(data["attempts"][1]["fallback"] == true);
    CHECK(primary.LoginCount() == 0);   // 探测失败/回退也不认证
    CHECK(fallback.LoginCount() == 0);

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    primary.Stop();
    fallback.Stop();
}

TEST_CASE("后台探测期间 get_status / get_log_tail 仍可立即响应") {
    // 主地址用本地「挂起」模拟器（10 秒不回包），确保状态查询确实发生在探测期间；
    // 不用 192.0.2.1：某些环境会立刻 unreachable，任务可能已经结束，断言就不稳定了。
    cnk::SimServer primary;
    cnk::SimServer fallback;
    std::string err;
    cnk::SimOptions hang;
    hang.fail_mode = 2;
    REQUIRE(primary.Start(hang, err));
    REQUIRE(fallback.Start(cnk::SimOptions{}, err));

    const auto conf = std::filesystem::temp_directory_path() /
                      "cnk_test_probe_async_status.json";
    cnk::AppConfig cfg = MakeCfg(primary.BaseUrl(), "/generate_204");
    cfg.settings.probe_timeout_seconds = 3;   // 挂起 10 秒，留出观察窗口
    REQUIRE(cnk::ConfigSaveTo(conf.u8string(), cfg, err));

    cnk::Scheduler sch(cfg);
    sch.SetFallbackOverride({fallback.BaseUrl() + "/generate_204", ""});

    const auto t_start = std::chrono::steady_clock::now();
    const nlohmann::json start =
        StartProbeJob(conf.u8string(), sch, "{\"saved\":true}");
    const auto start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t_start)
                              .count();
    REQUIRE_FALSE(start.contains("error"));
    const long long job = start["job"].get<long long>();
    CHECK(start_ms < 500);   // 启动命令必须立刻返回（慢的是后台线程）

    // 探测线程还在跑时，两个最常用的 IPC 命令必须立刻返回（旧实现会排队 2 秒）。
    const auto t0 = std::chrono::steady_clock::now();
    cnk::IpcRequest st;
    st.id = 201;
    st.cmd = "get_status";
    const auto status = cnk::HandleDaemonCommandAt(st, sch, conf.u8string());
    cnk::IpcRequest lg;
    lg.id = 202;
    lg.cmd = "get_log_tail";
    const auto logs = cnk::HandleDaemonCommandAt(lg, sch, conf.u8string());
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();

    CHECK(status.ok);
    CHECK(logs.ok);
    CHECK(elapsed < 1000);   // 远小于 3 秒主地址超时

    const nlohmann::json during = PollProbeJob(conf.u8string(), sch, job);
    REQUIRE_FALSE(during.contains("error"));
    CHECK(during["running"] == true);   // 确认状态查询确实发生在探测期间

    const nlohmann::json done = WaitProbeJob(conf.u8string(), sch, job);
    REQUIRE_FALSE(done.contains("error"));
    CHECK(done["data"]["used_fallback"] == true);

    std::error_code ec;
    std::filesystem::remove(conf, ec);
    primary.Stop();
    fallback.Stop();
}
