#include "doctest.h"
#include "core/ProbeTarget.h"
#include <algorithm>
#include <fstream>

// 与实测环境一致的 visit_blacklist
static const char* kPage =
    "<script>visit_blacklist=[\"1.1.1.1\",\"www.msftncsi.com\",\"land.xiaomi.net\","
    "\"detectportal.firefox.com\",\"www.apple.com\",\"generate_204\",\"ncsi.txt\","
    "\"success.txt\"];</script>";

TEST_CASE("解析实测 loadConfig 的 JSONP 黑名单") {
    // 真实响应是 dr1003({"visit_blacklist":[...]}) 的 JSONP：键值之间是冒号。
    // 早期实现只认 '='，对真实数据返回 false（审阅实测），此用例是回归保护。
    std::ifstream in(std::string(CNK_EVIDENCE_DIR) + "/loadconfig_185_801.json",
                     std::ios::binary);
    REQUIRE(in);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    std::vector<std::string> bl;
    REQUIRE(cnk::ParseVisitBlacklist(body, bl));
    CHECK(bl.size() == 15);
    cnk::ProbeTarget t;
    REQUIRE(cnk::SelectProbeTarget(bl, t));
    // 清单里同时有 msftncsi 与 captive.apple：按实测优先级选 Apple 那页
    //（2026-11-02 实测 134–204ms；msftncsi 历史上曾 0/4 不可达）
    CHECK(t.url == "http://captive.apple.com/hotspot-detect.html");
    CHECK(t.expect == "Success");
    CHECK(t.url.find("connect.rom.miui.com") == std::string::npos);
}

TEST_CASE("解析 visit_blacklist") {
    std::vector<std::string> bl;
    REQUIRE(cnk::ParseVisitBlacklist(kPage, bl));
    CHECK(bl.size() == 8);
    CHECK(std::find(bl.begin(), bl.end(), "www.msftncsi.com") != bl.end());
}

TEST_CASE("优先选中实测最快的 captive.apple，而非黑名单外地址") {
    // 同一份清单里同时给三个候选时，按实测优先级取 Apple 那页
    std::vector<std::string> bl = {"www.msftncsi.com", "detectportal.firefox.com",
                                  "captive.apple.com", "ncsi.txt", "success.txt"};
    cnk::ProbeTarget t;
    REQUIRE(cnk::SelectProbeTarget(bl, t));
    CHECK(t.url == "http://captive.apple.com/hotspot-detect.html");
    CHECK(t.expect == "Success");
    // 关键：绝不能选出 connect.rom.miui.com 之类不在清单内的地址
    CHECK(t.url.find("connect.rom.miui.com") == std::string::npos);
}

TEST_CASE("清单没有 captive.apple 时按 firefox → msftncsi 回落") {
    std::vector<std::string> bl;
    REQUIRE(cnk::ParseVisitBlacklist(kPage, bl));   // kPage 里没有 captive.apple
    cnk::ProbeTarget t;
    REQUIRE(cnk::SelectProbeTarget(bl, t));
    CHECK(t.url.find("detectportal.firefox.com") != std::string::npos);
    CHECK(t.expect == "success");

    // 连 firefox 也没有时，最后才轮到 msftncsi（历史 0/4 不可达，放队尾）
    cnk::ProbeTarget t2;
    REQUIRE(cnk::SelectProbeTarget({"www.msftncsi.com"}, t2));
    CHECK(t2.url.find("www.msftncsi.com") != std::string::npos);
    CHECK(t2.expect == "Microsoft NCSI");
}

TEST_CASE("清单为空时返回 false") {
    cnk::ProbeTarget t;
    CHECK_FALSE(cnk::SelectProbeTarget({}, t));
}

TEST_CASE("清单仅含 ncsi.txt 时仍选出 msftncsi 地址") {
    // spec §6.1：msftncsi 系的域名或路径条目都指向 msftncsi 探测地址
    std::vector<std::string> bl = {"ncsi.txt"};
    cnk::ProbeTarget t;
    REQUIRE(cnk::SelectProbeTarget(bl, t));
    CHECK(t.url.find("www.msftncsi.com") != std::string::npos);
}

TEST_CASE("选择失败时清空输出，不残留上次结果") {
    cnk::ProbeTarget t{"http://stale/", "stale"};
    CHECK_FALSE(cnk::SelectProbeTarget({}, t));
    CHECK(t.url.empty());
    CHECK(t.expect.empty());
}

TEST_CASE("仿冒域名不误命中候选") {
    // evil-msftncsi.com 不是 msftncsi 域名（边界匹配不命中 '-' 前缀）
    std::vector<std::string> bl = {"evil-msftncsi.com", "notsuccess.txt"};
    cnk::ProbeTarget t;
    CHECK_FALSE(cnk::SelectProbeTarget(bl, t));
}

TEST_CASE("无 visit_blacklist 时解析返回 false") {
    std::vector<std::string> bl;
    CHECK_FALSE(cnk::ParseVisitBlacklist("<html>none</html>", bl));
}

TEST_CASE("DefaultProbeTarget 返回内置默认值") {
    // 2026-11-10 迁移 router 端真机实证：苹果探测页在本网被 DNS 劫持，
    // 且上游 DNS 就是 AC；改用实测 204 / 0.038s / 无重定向的 hicloud generate_204。
    // expect 留空：204 走三层判定，200 无标识时判 BodyMismatch（不按门户处理）。
    auto t = cnk::DefaultProbeTarget();
    CHECK(t.url == "http://connectivitycheck.platform.hicloud.com/generate_204");
    CHECK(t.expect.empty());
}

TEST_CASE("黑名单含 hicloud 域名时可选中 generate_204（expect 留空）") {
    std::vector<std::string> bl = {"connectivitycheck.platform.hicloud.com"};
    cnk::ProbeTarget t;
    REQUIRE(cnk::SelectProbeTarget(bl, t));
    CHECK(t.url == "http://connectivitycheck.platform.hicloud.com/generate_204");
    CHECK(t.expect.empty());
}
