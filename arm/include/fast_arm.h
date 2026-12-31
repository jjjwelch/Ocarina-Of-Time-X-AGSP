/* fast_arm.h -- what the game sees of the drawing on the console, in place of libultraship's fast/interpreter.h and fast/backends/gfx_rendering_api.h.
 * The display lists are drawn by arm/src/gfx_arm.c. */
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "fast/types.h"
#include "fast/lus_gbi.h"
#include "fast/MtxBlends.h"
#include "fast/ucodehandlers.h"
#include "fast/debug/GfxDebugger.h"

namespace Fast {
enum FilteringMode { FILTER_THREE_POINT, FILTER_LINEAR, FILTER_NONE };
class GfxRenderingAPI;

struct GfxDimensions {
    float internal_mul;
    uint32_t width, height;
    float aspect_ratio;
};

/* the display lists' OPEN_DISPS notes, for a crash report: none are kept */
struct GfxExecStack {
    struct CodeDisp {
        const char* file;
        int line;
    };
    std::vector<CodeDisp> disp_stack{};
};
extern GfxExecStack g_exec_stack;

class Interpreter {
  public:
    void GetCurDimensions(uint32_t* width, uint32_t* height);
    void SetNativeDimensions(float width, float height);
    void RegisterBlendedTexture(const char* name, uint8_t* mask, uint8_t* replacement);
    void UnregisterBlendedTexture(const char* name);
    void TextureCacheDelete(const uint8_t* address);
    int GetTargetFps() const {
        return mTargetFps;
    }
    GfxDimensions mCurDimensions{ 1.0f, 640, 480, 4.0f / 3.0f };
    int mTargetFps = 20;
    int mInterpolationIndex = 0;
    float mInterpolationT = 1.0f; /* 0: the last tick, 1: this one */
};

void gfx_push_current_dir(char* path);
} // namespace Fast

extern "C" void gfx_texture_cache_clear();
extern "C" void gfx_shader_cache_clear();
extern "C" int gfx_create_framebuffer(uint32_t width, uint32_t height, uint32_t native_width, uint32_t native_height, uint8_t resize);
