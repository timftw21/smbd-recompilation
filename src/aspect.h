#pragma once

namespace smbd {
// The scene uses the display ratio, HUD art is authored at 4:3 and the
// minimap has its own 16:9 projection. Compute the conversions only once.
struct DisplayAspect {
    float ratio,canvas_width,short_width,hud_scale,map_scale,ui_aspect;
    constexpr DisplayAspect(float width,float height)
        : ratio(width/height),canvas_width(480*width/height),short_width(360*width/height),
          hud_scale((4*height)/(3*width)),map_scale((16*height)/(9*width)),ui_aspect((3*width)/(4*height)) {}
};

// Indexed by settings.cfg ID. Keep existing IDs independent of menu order.
inline constexpr DisplayAspect display_aspects[]={{4,3},{16,9},{21,9},{16,10}};
}
