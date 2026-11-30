#pragma once
#include <string>
#include "core/Http.h"

namespace cnk {

enum class Vendor { Unknown, Drcom, Eportal, Srun, Huawei };

// 按 spec §7 的顺序判定：Dr.COM 必须排在锐捷之前，
// 因为两者共用 /eportal/ 路径。响应体按 Content-Type 声明的编码
// 解码为 UTF-8 后再匹配中文指纹。
Vendor DetectVendor(const HttpResponse& resp);

// 仅按**正文**判断是否携带门户指纹（忽略 Server 头与 URL）。
// 用途：200 响应正文不匹配预期标识时，区分「明确门户」与「普通错误页」。
// 不能直接用 DetectVendor —— 它的最强规则是 Server 含 DrcomServer，会把同一
// 服务器返回的任何 200 错误页都判成门户，从而挡住备用地址尝试。
bool BodyHasPortalFingerprint(const HttpResponse& resp);

const char* VendorName(Vendor v);
Vendor VendorFromString(const std::string& s);

}  // namespace cnk
