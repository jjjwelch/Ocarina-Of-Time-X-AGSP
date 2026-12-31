// window_arm.cpp -- libultraship's window and "interpreter" on the console: the names the game's code calls, on gfx_arm.c and gpu_draw_arm.c.
#include "fast/Fast3dWindow.h"
#include "fast/FastMouseStateManager.h"
#include "fast/Fast3dGui.h"

#include "ship/Context.h"

extern "C" {
#include "arm.h"
#include "gpu_arm.h"
}
#include "oot_host.h"

static const MtxBlends* sBlends; // the matrices of the picture being made, or null: the display list's own

extern "C" const float* oot_mtx_between(const void* mtx) {
    if (sBlends == nullptr) return nullptr;
    const MtxF* m = sBlends->Find(mtx);
    return m != nullptr ? &m->mf[0][0] : nullptr;
}

extern "C" void gfx_texture_cache_clear() { gfx_forget(); }
extern "C" void gfx_shader_cache_clear() {}
extern "C" int gfx_create_framebuffer(uint32_t width, uint32_t height, uint32_t, uint32_t, uint8_t resize) { return gfx_frame_buffer((int)width, (int)height, resize); }

namespace Fast {
bool Fast3dGui::SupportsViewports() { return false; } // (its other methods are the window backends')
GfxExecStack g_exec_stack;
void gfx_push_current_dir(char*) {}

void Interpreter::GetCurDimensions(uint32_t* width, uint32_t* height) {
    *width = mCurDimensions.width;
    *height = mCurDimensions.height;
}
void Interpreter::SetNativeDimensions(float, float) {}
void Interpreter::RegisterBlendedTexture(const char* name, uint8_t* mask, uint8_t* replacement) { gfx_blended(name, mask, replacement); }
void Interpreter::UnregisterBlendedTexture(const char* name) { gfx_blended(name, nullptr, nullptr); }
void Interpreter::TextureCacheDelete(const uint8_t* address) { gfx_wrote(address); }

void FastMouseStateManager::ResetCursorVisibilityTimer() {}
void FastMouseStateManager::SetCursorVisibilityTime(uint32_t seconds) { mCursorVisibleSeconds = seconds; }
uint32_t FastMouseStateManager::GetCursorVisibilityTime() { return mCursorVisibleSeconds; }

static constexpr int kBackend = FAST3D_SDL_OPENGL;

Fast3dWindow::Fast3dWindow(std::shared_ptr<Ship::Gui> gui, std::shared_ptr<FastMouseStateManager> mouse) : Ship::Window(gui, mouse) {
    mInterpreter = std::make_shared<Interpreter>();
    AddAvailableWindowBackend(kBackend);
}
Fast3dWindow::Fast3dWindow(std::shared_ptr<Ship::Gui> gui) : Fast3dWindow(gui, std::make_shared<FastMouseStateManager>()) {}
Fast3dWindow::Fast3dWindow(std::vector<std::shared_ptr<Ship::GuiWindow>>) : Fast3dWindow(std::make_shared<Ship::Gui>()) {}
Fast3dWindow::Fast3dWindow() : Fast3dWindow(std::make_shared<Ship::Gui>()) {}
Fast3dWindow::~Fast3dWindow() {}

void Fast3dWindow::Init() {
    int w, h;
    SetWindowBackend(kBackend);
    mGfxDebugger = std::make_shared<GfxDebugger>();
    gfx_size(&w, &h);
    mInterpreter->mCurDimensions = { 1.0f, (uint32_t)w, (uint32_t)h, (float)w / (float)h };
}

void Fast3dWindow::Picture(Gfx* commands, const MtxBlends* blends) {
    sBlends = blends;
    gfx_picture(commands, mInterpreter->mInterpolationT);
    sBlends = nullptr;
}
bool Fast3dWindow::DrawAndRunGraphicsCommands(Gfx* commands, const std::unordered_map<Mtx*, MtxF>&) {
    Picture(commands, nullptr);
    return true;
}

int32_t Fast3dWindow::GetTargetFps() { return mInterpreter->mTargetFps; }
void Fast3dWindow::SetTargetFps(int32_t fps) { mInterpreter->mTargetFps = fps; }
void Fast3dWindow::SetMaximumFrameLatency(int32_t) {}
void Fast3dWindow::GetPixelDepthPrepare(float x, float y) { gfx_depth_ask(x, y); }
uint16_t Fast3dWindow::GetPixelDepth(float x, float y) { return gfx_depth(x, y); }
void Fast3dWindow::InitWindowManager() {}
void Fast3dWindow::SetTextureFilter(FilteringMode) {}
void Fast3dWindow::EnableSRGBMode() {}
void Fast3dWindow::SetRendererUCode(UcodeHandlers) {}
void Fast3dWindow::Close() { arm_exit_now(); }
void Fast3dWindow::RunGuiOnly() {}
void Fast3dWindow::StartFrame() {}
void Fast3dWindow::EndFrame() {}
bool Fast3dWindow::IsFrameReady() { return true; }
void Fast3dWindow::HandleEvents() {}
void Fast3dWindow::SetCursorVisibility(bool) {}
uint32_t Fast3dWindow::GetWidth() { return mInterpreter->mCurDimensions.width; }
uint32_t Fast3dWindow::GetHeight() { return mInterpreter->mCurDimensions.height; }
float Fast3dWindow::GetAspectRatio() { return mInterpreter->mCurDimensions.aspect_ratio; }
int32_t Fast3dWindow::GetPosX() { return 0; }
int32_t Fast3dWindow::GetPosY() { return 0; }
void Fast3dWindow::SetMousePos(Ship::Coords) {}
Ship::Coords Fast3dWindow::GetMousePos() { return { 0, 0 }; }
Ship::Coords Fast3dWindow::GetMouseDelta() { return { 0, 0 }; }
Ship::CoordsF Fast3dWindow::GetMouseWheel() { return { 0, 0 }; }
bool Fast3dWindow::GetMouseState(Ship::MouseBtn) { return false; }
void Fast3dWindow::SetMouseCapture(bool) {}
bool Fast3dWindow::IsMouseCaptured() { return false; }
uint32_t Fast3dWindow::GetCurrentRefreshRate() { return 60; }
bool Fast3dWindow::SupportsWindowedFullscreen() { return false; }
bool Fast3dWindow::CanDisableVerticalSync() { return false; }
void Fast3dWindow::SetResolutionMultiplier(float) {}
void Fast3dWindow::SetMsaaLevel(uint32_t) {}
void Fast3dWindow::SetFullscreen(bool) {}
bool Fast3dWindow::IsFullscreen() { return true; }
bool Fast3dWindow::IsRunning() { return true; }
uintptr_t Fast3dWindow::GetGfxFrameBuffer() { return 0; }
const char* Fast3dWindow::GetKeyName(int32_t) { return ""; }
std::string Fast3dWindow::GetWindowBackendName() { return "OpenGL ES"; }
void Fast3dWindow::SetCurrentDimensions(uint32_t, uint32_t) {}
void Fast3dWindow::SetCurrentDimensions(uint32_t, uint32_t, int32_t, int32_t) {}
void Fast3dWindow::SetCurrentDimensions(bool, uint32_t, uint32_t) {}
void Fast3dWindow::SetCurrentDimensions(bool, uint32_t, uint32_t, int32_t, int32_t) {}
Ship::WindowRect Fast3dWindow::GetPrimaryMonitorRect() { return { 0, 0, (int32_t)GetWidth(), (int32_t)GetHeight() }; }
std::weak_ptr<Interpreter> Fast3dWindow::GetInterpreterWeak() const { return mInterpreter; }
std::shared_ptr<GfxDebugger> Fast3dWindow::GetGfxDebugger() const { return mGfxDebugger; }
void GfxDebugger::RequestDebugging() {}
bool GfxDebugger::IsDebugging() const { return false; }
bool GfxDebugger::IsDebuggingRequested() const { return false; }
void GfxDebugger::DebugDisplayList(F3DGfx*) {}
void GfxDebugger::ResumeGame() {}
} // namespace Fast
