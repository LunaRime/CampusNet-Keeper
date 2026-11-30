using System.Text.Json.Nodes;

namespace CampusNet.UI.Services;

/// <summary>
/// 「测试探测地址」的请求参数。单独抽出来是为了能被 ContractCheck 钉住：
/// 默认必须带**输入框里的地址**（未保存也生效）；只有「测试已保存的主备策略」
/// 才显式 saved=true 且不带 url，避免又退回“永远测已保存配置”的旧行为。
/// </summary>
public static class ProbeRequest
{
    public static JsonObject BuildArgs(string? inputUrl, bool saved)
    {
        var args = new JsonObject { ["saved"] = saved };
        if (!saved)
        {
            var url = inputUrl?.Trim();
            if (!string.IsNullOrEmpty(url)) args["url"] = url;
        }
        return args;
    }
}
