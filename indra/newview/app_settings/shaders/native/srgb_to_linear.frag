// srgb_to_linear.frag: the finished sRGB picture decoded to linear colour, for the FSR upscaler's input (pipeline.cpp applyUpscale): AMD's guide asks for linear colour, the
// rest of the post chain works on sRGB. The target is half float: a linear picture in 8 bits bands in the darks. pairs with fullscreen.vert.

#include "lib/color.glsl"

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
    uint rk_ti_diffuseRect;
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

void main()
{
    vec4 diff = texture(rk_tbl2d[RK_HM(rk_ti_diffuseRect)], vary_fragcoord);
    frag_color = vec4(srgb_to_linear(diff.rgb), diff.a);
}
