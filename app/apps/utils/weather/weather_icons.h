#pragma once
// 天气状况图标 (2026-12-27, 参考 oneapp 主页天气图标同源移植)。
// 和风 qweather-icons 线稿 16 枚 (github.com/qwd/Icons; 图标许可 CC BY 4.0,
// 代码 MIT), 路径数据取自 oneapp oneapp.js 的 WX_ICON_D, 离线光栅化成 A8 纯
// alpha 蒙版内嵌固件 (weather_icons.c, gen_weather_icons.js 生成, 共 50KB)。
// LVGL 9.2 对非变换 A8 图直接取样式 image_recolor 上色 —— 一张蒙版随主题
// 变色, 等价 oneapp 的 fill: currentColor (set_style_image_recolor 必须给,
// 默认黑)。
//
// 选图与 oneapp wxIconApply 同链: 和风 now.icon 码 → open-meteo WMO
// weathercode 折算和风码 (夜间 晴/多云 昼码 +50 → 150/151/152) → 未知落阴云。
#include <lvgl.h>
#include <cstdint>

extern "C" {
// weather_icons.c: 16 个蒙版描述符, 下标 = wx_icon::Id
extern const lv_image_dsc_t* const wx_icon_table[];
}

namespace wx_icon {

// 蒙版边长 px (= gen_weather_icons.js 的生成边长, 改尺寸两处同步)
constexpr int kSize = 56;

// 键名与 oneapp WX_ICON_D 同名 (cloud = Overcast 同形兜底)
enum class Id : uint8_t {
    Clear, ClearN, Partly, PartlyN, Overcast, Shower, Thunder, Rain, RainM,
    RainH, Sleet, Snow, SnowH, Fog, Haze, Dust,
};

inline const lv_image_dsc_t* image(Id id) { return wx_icon_table[(int)id]; }

inline const char* name(Id id)
{
    static const char* const k[] = {"clear", "clearN", "partly", "partlyN", "overcast",
                                    "shower", "thunder", "rain", "rainM", "rainH", "sleet",
                                    "snow", "snowH", "fog", "haze", "dust"};
    return k[(int)id];
}

// 和风图标码 → 键 (oneapp WX_ICON_MAP 同表: 全 62 码按语义分桶; 未知落阴云)
inline Id fromQweather(int code)
{
    switch (code) {
    case 100: case 900:                                            return Id::Clear;
    case 150:                                                      return Id::ClearN;
    case 101: case 102: case 103:                                  return Id::Partly;
    case 151: case 152: case 153:                                  return Id::PartlyN;
    case 104:                                                      return Id::Overcast;
    case 300: case 301: case 350: case 351:                        return Id::Shower;
    case 302: case 303: case 304:                                  return Id::Thunder;
    case 305: case 309: case 314: case 399:                        return Id::Rain;
    case 306: case 315:                                            return Id::RainM;
    case 307: case 308: case 310: case 311: case 312:
    case 316: case 317: case 318:                                  return Id::RainH;
    case 313: case 404: case 405: case 406: case 456:              return Id::Sleet;
    case 400: case 401: case 407: case 408: case 457:              return Id::Snow;
    case 402: case 403: case 409: case 410: case 499:              return Id::SnowH;
    case 500: case 501: case 509: case 510: case 515:              return Id::Fog;
    case 502: case 511: case 512: case 513: case 514:              return Id::Haze;
    case 503: case 504: case 507: case 508:                        return Id::Dust;
    case 901: case 999:                                            // 热/冷极端 → 阴云兜底
    default:                                                       return Id::Overcast;
    }
}

// open-meteo WMO weathercode → 键: 折算和风码 (oneapp WX_WMO2Q 同表), 夜间
// (isDay=false) 晴/多云换月亮版; 未知码落阴云。
inline Id fromWmo(int wmo, bool isDay)
{
    int q;
    switch (wmo) {
    case 0:                     q = 100; break;
    case 1:                     q = 102; break;
    case 2:                     q = 101; break;
    case 3:                     q = 104; break;
    case 45: case 48:           q = 501; break;
    case 51: case 53: case 55:  q = 305; break;
    case 56: case 57:           q = 313; break;
    case 61:                    q = 305; break;
    case 63:                    q = 306; break;
    case 65:                    q = 307; break;
    case 66: case 67:           q = 313; break;
    case 71:                    q = 400; break;
    case 73:                    q = 401; break;
    case 75:                    q = 402; break;
    case 77:                    q = 400; break;
    case 80: case 81:           q = 300; break;
    case 82:                    q = 307; break;
    case 85: case 86:           q = 407; break;
    case 95:                    q = 302; break;
    case 96: case 99:           q = 304; break;
    default:                    return Id::Overcast;
    }
    if (!isDay && q >= 100 && q <= 104) q += 50;   // 150/151/152 (153 同形)
    return fromQweather(q);
}

}  // namespace wx_icon
