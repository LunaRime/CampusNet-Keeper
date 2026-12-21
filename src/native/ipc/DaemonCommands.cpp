#include "ipc/DaemonCommands.h"

#include "auth/AuthFactory.h"
#include "auth/Carrier.h"
#include "auth/Detector.h"
#include "core/ConfigForUi.h"
#include "core/Version.h"
#include "core/Paths.h"
#include "core/DiagExport.h"
#include "core/Encoding.h"
#include "core/LocalIp.h"
#include "core/Log.h"
#include "core/Probe.h"
#include "core/ProbePlan.h"
#include "store/Config.h"
#include "store/PortableSecret.h"
#include "sys/Autostart.h"
#include "json.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace cnk {

namespace {

IpcResponse Fail(const IpcRequest& req, const std::string& error) {
    IpcResponse r;
    r.id = req.id;
    r.ok = false;
    r.error = error;
    return r;
}

IpcResponse Ok(const IpcRequest& req, const std::string& data_json) {
    IpcResponse r;
    r.id = req.id;
    r.ok = true;
    r.data_json = data_json;
    return r;
}

// 取字符串参数：缺键/类型不符都返回空串。
// 不用 nlohmann 的 value()——它在类型不匹配时**抛异常**，而这里是服务线程，
// 异常逃出去就是进程静默死亡（曾被数值型 id 坑过一次）。
std::string StrArg(const nlohmann::json& j, const char* key) {
    if (!j.is_object() || !j.contains(key)) return {};
    const auto& v = j[key];
    if (!v.is_string()) return {};
    return v.get<std::string>();
}

// 取布尔参数：缺键/类型不符返回默认值。与 StrArg 同理，不用 value()，它会在类型
// 不匹配时抛异常 —— 这里是服务线程，异常逃出去会杀进程。
bool BoolArg(const nlohmann::json& j, const char* key, bool def) {
    if (!j.is_object() || !j.contains(key)) return def;
    const auto& v = j[key];
    return v.is_boolean() ? v.get<bool>() : def;
}

// 探测状态 → 界面字符串。BodyMismatch 单独给出，界面不能把它显示成
// 「被门户拦截」——那会误导用户以为需要去门户登录。
const char* ProbeStateName(NetState st) {
    switch (st) {
        case NetState::Online:         return "online";
        case NetState::PortalDetected: return "portal";
        case NetState::Offline:        return "offline";
        case NetState::BodyMismatch:   return "body_mismatch";
        default:                       return "unknown";
    }
}

// 探测结果 → 界面 JSON。同步 probe_target 与后台任务共用，避免两处字段漂移。
nlohmann::json ProbeDataJson(const ProbeOutcome& po) {
    nlohmann::json d;
    d["url"] = po.used_url;
    d["state"] = ProbeStateName(po.result.state);
    d["message"] = po.result.message;
    if (po.result.fail_stage != ProbeFailStage::None)
        d["fail_stage"] = ProbeFailStageName(po.result.fail_stage);
    d["status"] = po.result.response.status;
    d["elapsed_ms"] = po.total_ms;
    d["used_fallback"] = po.used_fallback;
    d["all_failed"] = po.all_failed;
    if (po.attempts.size() > 1 || po.used_fallback) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& at : po.attempts) {
            arr.push_back({
                {"url", at.url},
                {"fallback", at.fallback},
                {"elapsed_ms", at.elapsed_ms},
                {"status", at.result.response.status},
                {"state", ProbeStateName(at.result.state)},
            });
        }
        d["attempts"] = arr;
    }
    return d;
}

// 「测试探测地址」后台任务：IPC 线程只负责启动/查询，网络等待在独立线程里。
// 否则一个 6 秒的主地址超时会把单线程 PipeServer 钉死，状态/日志请求全部排队。
struct ProbeJobState {
    std::mutex mu;
    std::uint64_t next_id = 1;
    std::uint64_t id = 0;
    bool running = false;
    bool ok = false;
    nlohmann::json data = nlohmann::json::object();
    std::string error;
};

std::shared_ptr<ProbeJobState> ProbeJobStore() {
    static auto store = std::make_shared<ProbeJobState>();
    return store;
}

IpcResponse StartProbeJob(const IpcRequest& req, const std::shared_ptr<ProbeJobState>& st,
                          const Settings& settings, bool saved, const std::string& want,
                          const ProbeTarget& fallback) {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->running) {
            // 只允许一个后台探测：并发探测既浪费带宽，也会让界面把两次结果对错号。
            return Fail(req, "已有探测在跑，请等它结束后再试");
        }
        id = st->next_id++;
        st->id = id;
        st->running = true;
        st->ok = false;
        st->data = nlohmann::json::object();
        st->error.clear();
    }

    LogInfo(saved ? "界面开始后台测试已保存的主备策略"
                  : "界面开始后台测试探测地址：" + want);

    // 线程只持有 settings 的副本，不碰 Scheduler/配置对象 —— 界面关掉或守护重启
    // 都不会留下悬空引用；任务结果通过共享状态回传。
    try {
        std::thread([st, id, settings, saved, want, fallback]() mutable {
            std::string error;
            nlohmann::json data = nlohmann::json::object();
            try {
                ProbeOutcome po;
                if (saved) {
                    FallbackState scratch;   // 一次性：不改守护的「暂时沿用备用」状态
                    po = fallback.url.empty()
                             ? ProbeWithFallback(settings, scratch)
                             : ProbeWithFallbackUsing(settings, scratch, fallback);
                } else {
                    po = ProbeSingle(settings, want, settings.probe_expect);
                }
                data = ProbeDataJson(po);
                const std::string stage = po.result.fail_stage != ProbeFailStage::None
                    ? std::string("失败环节=") + ProbeFailStageName(po.result.fail_stage) + "｜"
                    : std::string();
                LogInfo("界面后台探测完成：" + po.used_url + "（" +
                        std::to_string(po.total_ms) + "ms，" +
                        (po.all_failed ? "全部不可用" : po.used_fallback ? "备用" : "主地址") +
                        "）：" + ProbeStateName(po.result.state) + "｜" + stage +
                        RedactSecrets(po.result.message));
            } catch (const std::exception& e) {
                error = std::string("探测异常：") + e.what();
            } catch (...) {
                error = "探测异常";
            }

            std::lock_guard<std::mutex> lk(st->mu);
            if (st->id != id) return;   // 被更新的任务替换：丢弃旧结果
            st->running = false;
            st->ok = error.empty();
            st->error = std::move(error);
            st->data = std::move(data);
        }).detach();
    } catch (const std::exception& e) {
        // 线程都起不来（资源耗尽）：必须把 running 复位，否则后续探测永远被拒。
        std::string msg = std::string("启动探测线程失败：") + e.what();
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->id == id) {
            st->running = false;
            st->ok = false;
            st->error = msg;
        }
        return Fail(req, msg);
    }

    nlohmann::json d;
    d["running"] = true;
    d["job"] = id;
    return Ok(req, d.dump());
}

// 分层证据的三种取值。⚠ -1 必须是 "unknown"，不能顺手写成 "ok"：
// 界面靠它决定"显示成功还是未知"，猜错就是把"没问过"谎报成"通了"（W3）。
const char* LayerStateName(int v) {
    return v == 1 ? "ok" : (v == 0 ? "fail" : "unknown");
}

}  // namespace

static IpcResponse HandleImpl(const IpcRequest& req, Scheduler& sch,
                               const std::string* cfg_path) {
    // 配置读取统一走这里：默认用 %APPDATA% 那份，测试可注入临时文件。
    // （写侧仍走 ConfigSave：它还要处理 config.json + secret.json 的拆分形态。）
    const auto load = [cfg_path](AppConfig& c, std::string& e) {
        return cfg_path ? ConfigLoadFrom(*cfg_path, c, e) : ConfigLoad(c, e);
    };

    if (req.cmd == "ping") {
        // 界面的存活探测。必须有这条：否则界面只能靠"未知命令"这种带错误的应答判断活着，
        // 语义含糊（2026-10-17 对真实守护进程跑契约时发现）。
        return Ok(req, R"({"state":"alive"})");
    }

    if (req.cmd == "get_status") {
        // 一次拿整份快照：逐个 getter 各加一次锁，拼出来的字段可能来自不同时刻；
        // 而且这里是 IPC 线程，绝不能直接摸调度线程正在改写的字段（W2）。
        const SchedulerSnapshot snap = sch.Snapshot();
        nlohmann::json d;
        d["state"] = RunStateName(snap.state);
        d["message"] = snap.message;
        d["paused"] = snap.paused;
        d["consecutive_auth_failures"] = snap.consecutive_auth_failures;
        d["retry_stopped"] = snap.retry_stopped;
        d["local_ip"] = snap.local_ip;
        // 「本机长什么样」的第二、三个字段：网关与它的 ARP 状态。
        // 只有 local_ip 时，界面无法区分「网关不通（二层断）」和「网关通但认证坏」——
        // 2026-11-01 那次故障就卡在这个层次上（ARP INCOMPLETE，但地址看起来一切正常）。
        d["gateway"] = snap.gateway;
        d["gateway_arp"] = ArpStateName(snap.gateway_arp);
        // 真实的"上次登录成功时间"（Scheduler::LastSuccessUnix 一直存在；此前误判为缺失）
        d["last_success"] = snap.last_success;
        // 四段链路各自的证据（W3）：界面不再拿一个总体 state 给四个节点染色。
        // 取值只有 ok / fail / unknown，unknown 只能显示「未知」。
        d["layers"] = {
            {"local", LayerStateName(snap.layer_local)},
            {"gateway", LayerStateName(snap.layer_gateway)},
            {"portal", LayerStateName(snap.layer_portal)},
            {"internet", LayerStateName(snap.layer_internet)},
        };
        // 实际请求的探测地址与是否走了备用（W5）：界面据此说"已切备用"，
        // 而不是让用户以为配置里的主地址在正常工作。
        d["probe_url"] = snap.probe_url;
        d["probe_fallback"] = snap.probe_fallback;
        return Ok(req, d.dump());
    }

    if (req.cmd == "set_pause") {
        const auto args = nlohmann::json::parse(req.args_json, nullptr, false);
        if (!args.is_object() || !args.contains("paused") || !args["paused"].is_boolean())
            return Fail(req, "set_pause 需要布尔参数 paused");
        const bool paused = args["paused"].get<bool>();
        sch.SetPaused(paused);
        LogInfo(paused ? "设置界面已暂停自动重连" : "设置界面已恢复自动重连");
        return Ok(req, nlohmann::json{{"paused", paused}}.dump());
    }

    if (req.cmd == "reconnect_now") {
        sch.ForceReconnect();
        LogInfo("设置界面触发了立即重连");
        return Ok(req, "{}");
    }

    if (req.cmd == "export_diagnostics") {
        // 日志页「导出诊断日志」（D1）：按时间窗取 **CNK 自己的** 日志，
        // **先脱敏再落盘**。只读日志文件 —— 不碰配置、不碰密码库，
        // 也不含原始门户回包（日志里本来就只有判定与失败原因）。
        const nlohmann::json a = nlohmann::json::parse(req.args_json, nullptr, false);
        DiagRange range;
        range.around_ts = StrArg(a, "around");
        range.around = !range.around_ts.empty();
        if (a.is_object() && a.contains("minutes") && a["minutes"].is_number_integer())
            range.minutes = a["minutes"].get<int>();

        const std::string out_dir = AppDataSubDir("diagnostics");
        if (out_dir.empty()) return Fail(req, "无法创建导出目录（%APPDATA%\\CampusNet-Keeper\\diagnostics）");

        const std::string build =
            std::string("CampusNet-Keeper ") + VersionString() + " / " + BuildStampString();
        const DiagResult r = ExportDiagnostics(CurrentLogDir(), out_dir, build, range);
        if (!r.ok) return Fail(req, "导出诊断日志失败：" + r.error);

        nlohmann::json d;
        d["path"] = r.path;
        d["lines"] = r.lines;
        d["truncated"] = r.truncated;
        d["sources"] = r.sources;
        d["missing"] = r.missing;
        LogInfo("已导出诊断日志：" + r.path + "（" + std::to_string(r.lines) + " 行" +
                (r.truncated ? "，已截断" : "") + "）");
        return Ok(req, d.dump());
    }

    if (req.cmd == "probe_target") {
        // 高级设置里的「测试探测地址」：**只探测**，不认证、不保存、不动守护的回退状态。
        // url 为空 = 按守护的现行策略测（主地址优先，必要时回退）。
        const nlohmann::json a = nlohmann::json::parse(req.args_json, nullptr, false);
        const std::string want = StrArg(a, "url");

        AppConfig cfg;
        std::string err;
        if (!load(cfg, err)) return Fail(req, "读取配置失败：" + err);

        // 空 url = 按守护的现行策略测（主地址优先，必要时回退）；
        // 指定 url = 只测那一个，**不换目标**（用户测的是 A，不能拿 B 的结果糊弄）。
        const ProbeOutcome po = want.empty()
            ? sch.ProbeNowWithFallback(cfg.settings)
            : ProbeSingle(cfg.settings, want, cfg.settings.probe_expect);

        const nlohmann::json d = ProbeDataJson(po);
        const std::string stage = po.result.fail_stage != ProbeFailStage::None
            ? std::string("失败环节=") + ProbeFailStageName(po.result.fail_stage) + "｜"
            : std::string();
        LogInfo("界面测试了探测地址：" + po.used_url + "（" +
                std::to_string(po.total_ms) + "ms，" +
                (po.all_failed ? "全部不可用" : po.used_fallback ? "备用" : "主地址") + "）：" +
                ProbeStateName(po.result.state) + "｜" + stage +
                RedactSecrets(po.result.message));
        return Ok(req, d.dump());
    }

    if (req.cmd == "probe_target_async") {
        // 后台探测：立即返回 job id，界面轮询 probe_target_result。
        // 网络等待不在 IPC 线程上，探测期间 get_status / get_log_tail 不会被堵住。
        const nlohmann::json a = nlohmann::json::parse(req.args_json, nullptr, false);
        const std::string want = StrArg(a, "url");
        // 默认：给了 url 就测这个地址；没给就按已保存的主备策略。
        // saved=true 可显式要求「已保存的主备策略」，此时忽略 url。
        const bool saved = BoolArg(a, "saved", want.empty());
        if (!saved && want.empty()) return Fail(req, "探测地址为空");

        AppConfig cfg;
        std::string err;
        if (!load(cfg, err)) return Fail(req, "读取配置失败：" + err);

        // 备用地址覆盖值只在测试/诊断用；启动前快照，后台线程不碰 Scheduler。
        const ProbeTarget fb = sch.FallbackOverrideSnapshot();
        return StartProbeJob(req, ProbeJobStore(), cfg.settings, saved, want, fb);
    }

    if (req.cmd == "probe_target_result") {
        // 后台探测的查询端点：只拷共享状态，毫秒级返回，不等待网络。
        const nlohmann::json a = nlohmann::json::parse(req.args_json, nullptr, false);
        std::uint64_t want_id = 0;
        if (a.is_object() && a.contains("job") && a["job"].is_number_integer()) {
            const long long n = a["job"].get<long long>();
            if (n > 0) want_id = static_cast<std::uint64_t>(n);
        }

        const auto st = ProbeJobStore();
        std::lock_guard<std::mutex> lk(st->mu);
        nlohmann::json d;
        d["job"] = st->id;
        d["running"] = st->running;
        if (want_id != 0 && want_id != st->id) {
            d["stale"] = true;
            return Ok(req, d.dump());
        }
        if (st->id != 0 && !st->running) {
            d["ok"] = st->ok;
            if (st->ok) d["data"] = st->data;
            else d["error"] = st->error.empty() ? "探测失败" : st->error;
        }
        return Ok(req, d.dump());
    }

    if (req.cmd == "get_log_tail") {
        // 界面每 2 秒拉一次。行数只是上限，**真正要守住的是序列化后的字节数**：
        // PipeProtocol.MaxResponseBytes = 32KB，超了整个响应不可用，界面就再也看不到日志
        // （旧实现只限 200 行；一行 400 字节的取证日志就能把它撑爆）。预算 24KB，
        // 剩下的留给 JSON 外壳、转义与将来新增字段。
        constexpr size_t kLogBudgetBytes = 24 * 1024;
        const std::vector<std::string> all = LogTail(200);

        std::vector<std::string> picked;
        size_t used = 0;
        bool truncated = false;
        // 从最新往旧取：宁可少给旧行，也不能把最新的事件切掉
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            // 按真实序列化长度计代价（转义会膨胀），别用 strlen 估
            const size_t cost = nlohmann::json(*it).dump().size() + 1;   // +1 逗号
            if (used + cost > kLogBudgetBytes) { truncated = true; break; }
            used += cost;
            picked.push_back(*it);
        }
        std::reverse(picked.begin(), picked.end());

        nlohmann::json d;
        d["lines"] = picked;
        // 前端据此提示「只显示最近 N 行」，而不是让人以为日志就这么点
        d["truncated"] = truncated;
        return Ok(req, d.dump());
    }

    if (req.cmd == "get_config") {
        AppConfig cfg;
        std::string err;
        if (!load(cfg, err)) {
            // 配置损坏时也把错误送回去，而不是让界面以空白示人
            return Fail(req, "读取配置失败：" + err);
        }
        // ⚠ 这里必须走 ConfigForUiJson：它会剥掉 password_enc（DPAPI 密文，
        // 同用户的 UI 进程能解开它）只留 has_password。
        return Ok(req, ConfigForUiJson(cfg));
    }

    if (req.cmd == "set_config") {
        const nlohmann::json args = nlohmann::json::parse(req.args_json, nullptr, false);
        if (args.is_discarded() || !args.is_object() || !args.contains("config")) {
            return Fail(req, "set_config 缺少 config 参数");
        }
        // config 可以是对象，也可以是字符串形式的 JSON（两种客户端写法都容忍）
        std::string ui_json = args["config"].is_string() ? args["config"].get<std::string>()
                                                        : args["config"].dump();

        AppConfig existing;
        std::string lerr;
        const bool have_existing = load(existing, lerr);

        AppConfig merged;
        std::string merr;
        if (!MergeUiConfig(ui_json, have_existing ? existing : AppConfig{}, merged, merr)) {
            return Fail(req, merr);
        }

        std::string serr;
        if (!ConfigSave(merged, serr)) {
            return Fail(req, "保存失败：" + serr);
        }
        sch.SetConfig(merged);   // 热重载：不重启即生效

        // 开机自启是「配置项 → 注册表」的副作用：界面里一开关就要立刻生效，
        // 不能等下次启动（否则用户会以为开关没生效，重启后才发现没自启）。
        //
        // ⚠ 失败**不能只写日志**（W4）：配置确实存下去了，但自启没生效，
        // 界面如果只显示"已保存"，用户会以为开关成功了。把结果放进回包，
        // 让 UI 能说清「保存成功 / 自启没同步」这两件事。
        bool autostart_ok = true;
        std::string autostart_err;
        {
            std::string aerr;
            const bool want = merged.settings.autostart;
            if (!SyncAutostart(want, aerr)) {
                autostart_ok = false;
                autostart_err = aerr;
                LogWarn("同步开机自启失败：" + aerr);
            } else {
                LogInfo(std::string("设置界面更新了开机自启：") +
                        (want ? "已登记（HKCU Run 键）" : "已关闭（已移除 Run 键）"));
            }
        }

        LogInfo("配置已由设置界面更新并热重载");
        nlohmann::json d;
        d["saved"] = true;
        d["autostart_synced"] = autostart_ok;
        if (!autostart_ok) d["autostart_error"] = autostart_err;
        return Ok(req, d.dump());
    }

    if (req.cmd == "test_profile") {
        // 用指定档案做一次「探测 → 识别 → 登录」，把全过程回给界面（现场排查用）。
        // ⚠ 这是**用户主动触发**的联网动作（会真的尝试登录），不是后台自动行为。
        const nlohmann::json args = nlohmann::json::parse(req.args_json, nullptr, false);
        const std::string want =
            args.is_object() ? args.value("profile", std::string{}) : std::string{};

        AppConfig cfg;
        std::string err;
        if (!load(cfg, err)) return Fail(req, "读取配置失败：" + err);

        const Profile* target = nullptr;
        for (const auto& p : cfg.profiles)
            if (p.name == want) {
                target = &p;
                break;
            }
        // 绝不回退到第一份档案（W4）：用户点的是「测试这个档案」，
        // 悄悄换一个去试，成功/失败都会把人引到错误结论上。
        if (target == nullptr) {
            return Fail(req, want.empty()
                                 ? "没有指定要测试的档案"
                                 : "找不到档案「" + want + "」（可能已被删除或改名，请先保存再试）");
        }
        if (target->password.empty())
            return Fail(req, target->password_foreign
                                 ? "该档案的密码来自其他电脑/账号，本机解不开：请重新输入，或用「密码迁移」导出导入"
                                 : "该档案没有可用密码（请先在设置界面输入并保存）");

        const ProbeResult pr = ProbeOnce(cfg.settings);
        const Vendor vendor = DetectVendor(pr.response);

        NetContext ctx;
        ctx.local_ip = sch.LocalIp();
        ctx.portal_url = cfg.settings.probe_url;
        ctx.portal_body = DecodeBody(pr.response);
        ctx.server_header = pr.response.server;

        auto auth = CreateAuth(vendor, *target);
        const LoginResult lr = auth->Login(*target, ctx);

        nlohmann::json d;
        d["probe_state"] = pr.state == NetState::Online    ? "online"
                           : pr.state == NetState::Offline ? "offline"
                                                           : "portal";
        d["probe_message"] = pr.message;
        d["vendor"] = VendorName(vendor);
        d["strategy"] = auth->Name();
        d["success"] = lr.success;
        d["message"] = lr.message;
        // 请求一律脱敏后再回给界面（与 --test-login 的输出同规矩）
        d["request_url"] = RedactSecrets(lr.request_url);
        d["request_body"] = RedactSecrets(lr.request_body);
        LogInfo(std::string("界面触发测试登录：") + (lr.success ? "成功" : "失败") +
                "，策略=" + auth->Name() +
                "，探测=" + ProbeStateName(pr.state) + "（" + RedactSecrets(pr.message) + "）" +
                "，信息=" + RedactSecrets(lr.message));
        return Ok(req, d.dump());
    }

    if (req.cmd == "get_carrier_options") {
        // 从最近一次门户页面解析运营商；取不到就回空数组，界面会回退内置预设
        nlohmann::json d;
        d["options"] = nlohmann::json::array();
        CarrierList cl;
        if (ParseCarrier(sch.LastPortalBody(), cl)) {
            d["title"] = cl.title;
            d["default_id"] = cl.default_id;
            for (const auto& o : cl.options) {
                d["options"].push_back({{"id", o.id}, {"name", o.name}, {"suffix", o.suffix}});
            }
        }
        return Ok(req, d.dump());
    }

    if (req.cmd == "export_secret" || req.cmd == "import_secret") {
        // 整段包住：路径可能含非法 UTF-8（fs::u8path 会抛），文件 IO 也可能抛。
        // 服务线程里异常逃出去 = 进程静默死亡（铁律）。
        try {
            // 密码迁移的两个动作都由守护进程做：明文只在守护进程里出现，
            // 界面只负责选路径、收口令（与 password_plain 同一条安全边界）。
            const nlohmann::json args = nlohmann::json::parse(req.args_json, nullptr, false);
            if (args.is_discarded() || !args.is_object())
                return Fail(req, "参数不是合法 JSON 对象");
            const std::string path = StrArg(args, "path");
            const std::string passphrase = StrArg(args, "passphrase");
            const std::string want = StrArg(args, "profile");
            if (path.empty()) return Fail(req, "缺少文件路径");
            if (passphrase.empty()) return Fail(req, "口令不能为空（至少 6 位）");

            if (req.cmd == "export_secret") {
                AppConfig cfg;
                std::string err;
                if (!load(cfg, err)) return Fail(req, "读取配置失败：" + err);

                const Profile* target = nullptr;
                for (const auto& p : cfg.profiles)
                    if (p.name == want || p.username == want) { target = &p; break; }
                if (target == nullptr) target = ActiveProfile(cfg);
                if (target == nullptr) return Fail(req, "没有可导出的档案");
                if (!target->has_password || target->password.empty())
                    return Fail(req, target->password_foreign
                                         ? "该档案的密码来自其他电脑/账号，本机解不开，无法导出"
                                         : "该档案还没有密码，无法导出");

                PortableSecret s;
                s.profile = target->name;
                s.username = target->username;
                s.password = target->password;

                std::string json, xerr;
                if (!ExportPortableSecret(s, passphrase, json, xerr))
                    return Fail(req, "导出失败：" + xerr);

                std::error_code ec;
                const std::filesystem::path p = std::filesystem::u8path(path);
                if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
                std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
                if (!ofs) return Fail(req, "无法写入该路径：" + path);
                ofs << json;
                ofs.flush();
                if (!ofs) return Fail(req, "写入失败：" + path);

                nlohmann::json d;
                d["path"] = path;
                d["profile"] = s.profile;
                d["username"] = s.username;
                LogInfo("界面导出了密码（档案=" + s.profile + "，文件=" + path + "）");
                return Ok(req, d.dump());
            }

            // import_secret
            std::ifstream ifs(std::filesystem::u8path(path), std::ios::binary);
            if (!ifs) return Fail(req, "无法读取该文件：" + path);
            const std::string text((std::istreambuf_iterator<char>(ifs)),
                                   std::istreambuf_iterator<char>());

            PortableSecret s;
            std::string xerr;
            if (!ImportPortableSecret(text, passphrase, s, xerr))
                return Fail(req, "导入失败：" + xerr);

            AppConfig existing;
            std::string lerr;
            const bool have_existing = load(existing, lerr);
            AppConfig cfg = have_existing ? existing : AppConfig{};

            const std::string target_user = want.empty() ? s.username : want;
            if (target_user.empty()) return Fail(req, "文件里没有账号信息，请指定目标档案");
            const size_t before = cfg.profiles.size();
            if (!SetProfilePassword(cfg, target_user, s.password, xerr))
                return Fail(req, "写入密码失败：" + xerr);

            std::string serr;
            if (!ConfigSave(cfg, serr)) return Fail(req, "保存失败：" + serr);
            sch.SetConfig(cfg);

            nlohmann::json d;
            d["username"] = target_user;
            d["created_new_profile"] = cfg.profiles.size() > before;
            LogInfo("界面导入了密码（档案=" + target_user + "）");
            return Ok(req, d.dump());
        } catch (const std::exception& e) {
            return Fail(req, std::string("密码迁移失败：") + e.what());
        }
    }

    return Fail(req, "未知命令: " + req.cmd);
}

IpcResponse HandleDaemonCommand(const IpcRequest& req, Scheduler& sch) {
    return HandleImpl(req, sch, nullptr);
}

IpcResponse HandleDaemonCommandAt(const IpcRequest& req, Scheduler& sch,
                                  const std::string& config_path) {
    return HandleImpl(req, sch, &config_path);
}

}  // namespace cnk
