/* Run the opt-in generator checks without a GPU or the Vulkan backend.
 * The emitted GLSL is also compiled by glsl_split where that target exists. */
#include "d3d8_glsl.h"
#include <stdio.h>
#include <string.h>
#ifdef SHADOW_TEST_GLSLANG
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

static int compile_glsl(const char *source)
{
    glslang_input_t in;
    glslang_shader_t *shader;
    glslang_program_t *program;
    int ok;
    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = GLSLANG_STAGE_FRAGMENT;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_5;
    in.default_version = 450;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT;
    in.resource = glslang_default_resource();
    in.code = source;
    shader = glslang_shader_create(&in);
    if (!shader) return 0;
    ok = glslang_shader_preprocess(shader, &in) && glslang_shader_parse(shader, &in);
    if (!ok) fprintf(stderr, "GLSL: %s\n", glslang_shader_get_info_log(shader));
    if (ok) {
        program = glslang_program_create();
        if (!program) ok = 0;
        else {
            glslang_program_add_shader(program, shader);
            ok = glslang_program_link(program, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT);
            if (!ok) fprintf(stderr, "link: %s\n", glslang_program_get_info_log(program));
            if (ok) {
                glslang_program_SPIRV_generate(program, GLSLANG_STAGE_FRAGMENT);
                ok = glslang_program_SPIRV_get_size(program) > 0;
            }
            glslang_program_delete(program);
        }
    }
    glslang_shader_delete(shader);
    return ok;
}
#endif

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)

int main(void)
{
    static const char *const ops[8] = { NULL, "<", "==", "<=", ">", "!=", ">=", NULL };
    static char src[256 * 1024], base[256 * 1024], needle[160];
    NV2ACombinerState st;
    int stage, fn, hdr;
    memset(&st, 0, sizeof st);
#ifdef SHADOW_TEST_GLSLANG
    CHECK(glslang_initialize_process());
#endif
    for (stage = 0; stage < 4; stage++) st.tex_mode[stage] = NV2A_TEXMODE_2D;
    for (hdr = 0; hdr < 2; hdr++) {
        st.amped_shadow_mask = 0;
        st.amped_shadow_func = 0;
        CHECK((hdr ? d3d8_combiners_generate_glsl_hdr(&st, base, sizeof base) :
                     d3d8_combiners_generate_glsl(&st, base, sizeof base)) > 0);
        st.amped_shadow_func = 7;
        CHECK((hdr ? d3d8_combiners_generate_glsl_hdr(&st, src, sizeof src) :
                     d3d8_combiners_generate_glsl(&st, src, sizeof src)) > 0);
        CHECK(strcmp(src, base) == 0);
        for (stage = 0; stage < 4; stage++) for (fn = 0; fn < 8; fn++) {
            st.amped_shadow_mask = (uint8_t)(1u << stage);
            st.amped_shadow_func = (uint8_t)fn;
            CHECK((hdr ? d3d8_combiners_generate_glsl_hdr(&st, src, sizeof src) :
                         d3d8_combiners_generate_glsl(&st, src, sizeof src)) > 0);
#ifdef SHADOW_TEST_GLSLANG
            CHECK(compile_glsl(src));
#endif
            snprintf(needle, sizeof needle, "uniform sampler2D tex%d;", stage);
            CHECK(strstr(src, needle));
            if (fn == 0 || fn == 7)
                snprintf(needle, sizeof needle, "x%d = vec4(%s);", 8 + stage, fn ? "1.0" : "0.0");
            else
                snprintf(needle, sizeof needle, "x%d = vec4(sd %s rz ? 1.0 : 0.0);", 8 + stage, ops[fn]);
            CHECK(strstr(src, needle));
            if (fn > 0 && fn < 7) {
                snprintf(needle, sizeof needle, "(i_t%d.xy / i_t%d.w) * pc.tex_scale[%d].xy", stage, stage, stage);
                CHECK(strstr(src, needle));
                snprintf(needle, sizeof needle, "texture(tex%d, uv, pc.tex_bias[%d]).r", stage, stage);
                CHECK(strstr(src, needle));
                snprintf(needle, sizeof needle, "clamp(i_t%d.z / i_t%d.w, 0.0, 16777215.0)", stage, stage);
                CHECK(strstr(src, needle));
                CHECK(strstr(src, "floor(clamp(texture("));
            }
        }
    }
    /* Only the recognised snow draw opts into the material shader. Both
     * variants keep the original PROJECT2D coordinates and alpha. */
    memset(&st, 0, sizeof st);
    for (stage = 0; stage < 4; stage++) st.tex_mode[stage] = NV2A_TEXMODE_2D;
    for (fn = 0; fn < 3; fn++) {
        st.tex_mode[2] = fn == 0 ? NV2A_TEXMODE_2D :
                         fn == 1 ? AMPED_TEXMODE_SNOW : AMPED_TEXMODE_WIND_SNOW;
        CHECK(d3d8_combiners_generate_glsl(&st, src, sizeof src) > 0);
        CHECK(strstr(src, "uniform sampler2D tex2;"));
        CHECK(strstr(src, "uv /= i_t2.w;"));
        CHECK((strstr(src, "x10.rgb = crystals(x10.rgb)") != NULL) == (fn != 0));
        CHECK((strstr(src, "#define AMPED_WIND_SNOW 1") != NULL) == (fn == 2));
        CHECK(!strstr(src, "x10.a = crystals"));
#ifdef SHADOW_TEST_GLSLANG
        CHECK(compile_glsl(src));
#endif
    }
    puts("Standard, snow and wind material selection passed");
    st.tex_mode[2] = NV2A_TEXMODE_NONE;
    st.tex_mode[1] = AMPED_TEXMODE_PINE;
    for (fn = 0; fn < 4; fn++) {
        st.tex_mode[0] = fn == 3 ? AMPED_TEXMODE_SNOW_PINE :
                         fn == 2 ? AMPED_TEXMODE_RIME_FADE : fn ? AMPED_TEXMODE_RIME : NV2A_TEXMODE_2D;
        CHECK(d3d8_combiners_generate_glsl(&st, src, sizeof src) > 0);
        CHECK(strstr(src, "uniform sampler2D tex0;"));
        CHECK(strstr(src, "textureProjLod(tex1, i_t1, 0.0)"));
        CHECK(strstr(src, "uv /= i_t0.w;"));
        CHECK((strstr(src, "x8.rgb=mix(") != NULL) == (fn != 0));
        CHECK((strstr(src, "smoothstep(.99895,.99935,gl_FragCoord.z)") != NULL) == (fn >= 2));
        CHECK((strstr(src, "if(stepUV.x>=0.)") != NULL) == (fn >= 2));
        CHECK((strstr(src, "pineCrown") != NULL) == (fn == 3));
        CHECK((strstr(src, "if(stepUV.x < -1.5)") != NULL) == (fn == 3));
        CHECK(!strstr(src, "x8.a="));
        CHECK(!strstr(src, "crystals("));
#ifdef SHADOW_TEST_GLSLANG
        CHECK(compile_glsl(src));
#endif
    }
    puts("Pine lighting and rime variants passed");
    /* Only the airborne wake gets the UV taper. Preserve the existing
     * point-sprite rim and run the guest alpha test before feathering. */
    for (fn = 0; fn <= AMPED_POWDER_WAKE; ++fn) {
        memset(&st, 0, sizeof st);
        st.tex_mode[0] = NV2A_TEXMODE_2D;
        st.amped_powder_detail = (uint8_t)fn;
        if (fn == AMPED_POWDER_RIM) {
            st.tex_mode[3] = NV2A_TEXMODE_2D;
            st.alpha_kill = 0xf0;
        }
        CHECK(d3d8_combiners_generate_glsl(&st, src, sizeof src) > 0);
        const char *fade = strstr(src, "res.a *= smoothstep");
        const char *test = strstr(src, "if (!ok) discard;");
        CHECK((fade != NULL) == (fn == AMPED_POWDER_WAKE));
        CHECK((strstr(src, "float rim = smoothstep") != NULL) == (fn == AMPED_POWDER_RIM));
        if (fade) CHECK(test && test < fade && strstr(fade, "o_color = res;"));
#ifdef SHADOW_TEST_GLSLANG
        CHECK(compile_glsl(src));
#endif
    }
    puts("Standard, board spray and airborne wake variants passed");
#ifdef SHADOW_TEST_GLSLANG
    glslang_finalize_process();
    puts("64 experimental shadow GLSL variants compiled to SPIR-V; 2 disabled baselines passed");
#else
    puts("64 experimental shadow GLSL variants and 2 disabled baselines passed");
#endif
    return 0;
}
