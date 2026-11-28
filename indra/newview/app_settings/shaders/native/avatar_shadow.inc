// avatar_shadow.inc: the loose uniform block of the system avatar's shadow programs (avatar_shadow.vert and avatar_shadow.frag include this file, so both stages declare the same block). The record is the
// geometry packet record of the rigged form (the worker writes the addresses of the rows and of the model blocks), the parts' palettes, textures and colours are in the rows. Defines of the manifest line:
// SHADOW_ALPHA (the alpha tested casters), SHADOW_COLOR_ALPHA (the part's colour alpha counts too).

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    uvec2 rk_packet_table;      // the rows of the record (written by the draw record)
    uvec2 rk_packet_models;     // the model blocks of the record (matrix 0: the pass's view alone, its modelview * projection is the pass's view projection)
#ifdef SHADOW_ALPHA
    float minimum_alpha;        // below it a texel casts only every other pixel column
#endif
};
