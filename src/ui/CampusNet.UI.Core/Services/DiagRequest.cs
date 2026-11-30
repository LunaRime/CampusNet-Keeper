using System.Globalization;
using System.Text.Json.Nodes;

namespace CampusNet.UI.Services;

/// <summary>
/// Windows 诊断导出的时间窗参数。默认最近 15 分钟；勾选「故障时刻」后
/// 发送后端已支持的 around（前后各 2 分钟），不再由界面写死 15 分钟。
/// </summary>
public static class DiagRequest
{
    public const int DefaultMinutes = 15;
    public const string TimeFormat = "yyyy-MM-dd HH:mm:ss";

    public static bool TryBuild(bool useAround, string? aroundText,
                                out JsonObject args, out string error)
    {
        args = new JsonObject();
        error = "";
        if (!useAround)
        {
            args["minutes"] = DefaultMinutes;
            return true;
        }

        var text = aroundText?.Trim() ?? "";
        if (!DateTime.TryParseExact(text, TimeFormat, CultureInfo.InvariantCulture,
                                    DateTimeStyles.None, out _))
        {
            error = "故障时刻格式应为 YYYY-MM-DD HH:MM:SS";
            return false;
        }
        args["around"] = text;
        return true;
    }
}
