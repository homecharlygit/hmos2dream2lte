/*
 * dream2lte: always-on display clock.
 *
 * HarmonyOS draws the always-on screen once (wallpaper, clock, date, notifications) and expects Huawei's sensorhub to
 * redraw the clock every minute while the phone sleeps. aod_emu (src/aod) stands in for the sensorhub: at every
 * minute boundary it wakes the phone and signals /dev/aod_display. Here the four clock digits are drawn again over
 * the frame on the panel: each slot gets the wallpaper back, then the digit from aod_service's own digit strip,
 * blended (the bitmaps are premultiplied RGBA).
 */
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "../../../aod/aod_display.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

/* dst: the frame (pitch bytes per row); bgra: the frame stores B, G, R, A (DRM ARGB/XRGB) instead of R, G, B, A */
bool HmosAodDrawDigits(uint8_t *dst, uint32_t pitch, uint32_t frameW, uint32_t frameH, bool bgra,
    const aod_disp_info &in, const uint8_t *font, size_t fontLen, const uint8_t *wall, size_t wallLen)
{
    const uint32_t dw = in.digit_w, dh = in.digit_h, sw = in.screen_w, sh = in.screen_h;
    if (dw == 0 || dh == 0 || sw != frameW || sh != frameH || fontLen < static_cast<size_t>(dw) * dh * 4 * 10 ||
        wallLen < static_cast<size_t>(sw) * sh * 4) {
        return false;
    }
    uint32_t digits[AOD_DISP_SLOTS] = { in.hour / 10, in.hour % 10, in.minute / 10, in.minute % 10 };
    const int r = bgra ? 2 : 0, b = bgra ? 0 : 2;
    for (int k = 0; k < AOD_DISP_SLOTS; k++) {
        int32_t sx = in.slot_x[k], sy = in.slot_y[k];
        if (sx < 0 || sy < 0 || static_cast<uint32_t>(sx) + dw > sw || static_cast<uint32_t>(sy) + dh > sh ||
            digits[k] > 9) {
            return false;
        }
        for (uint32_t y = 0; y < dh; y++) {
            const uint8_t *g = font + (static_cast<size_t>(digits[k]) * dh + y) * dw * 4;
            const uint8_t *bg = wall + (static_cast<size_t>(sy + y) * sw + sx) * 4;
            uint8_t *o = dst + static_cast<size_t>(sy + y) * pitch + static_cast<size_t>(sx) * 4;
            for (uint32_t x = 0; x < dw; x++, g += 4, bg += 4, o += 4) {
                uint32_t inv = 255 - g[3];
                o[r] = static_cast<uint8_t>(std::min<uint32_t>(255, g[0] + (bg[0] * inv + 127) / 255));
                o[1] = static_cast<uint8_t>(std::min<uint32_t>(255, g[1] + (bg[1] * inv + 127) / 255));
                o[b] = static_cast<uint8_t>(std::min<uint32_t>(255, g[2] + (bg[2] * inv + 127) / 255));
                o[3] = 255;
            }
        }
    }
    return true;
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
