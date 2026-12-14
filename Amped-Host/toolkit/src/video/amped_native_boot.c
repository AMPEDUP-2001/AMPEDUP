/* Private opt-in boot renderer. Only the player's verified scene pack is
 * consumed. The OpenGL context and sound device close before Vulkan starts. */
#include <windows.h>
#include <bcrypt.h>
#include <SDL.h>
#include "xbox_settings.h"
#include "boot_renderer.inc"

static void report(const char *text)
{
    XR_NOTICE("[STARTUP] %s\n", text);
}

static int read_scene(const WCHAR *path, unsigned char *data, DWORD size)
{
    /* xbox-boot-re tools/pack/xboot.pak.sha256. Never pass an arbitrary
     * file to the renderer, whose mesh indices assume the original data. */
    static const BYTE expected[] = {
        0xf6,0xcd,0x4a,0xec,0xe9,0x5c,0xe8,0xaa,0x3f,0x02,0xf9,0x0a,0x55,0x6e,0xb2,0xd0,
        0x11,0x1c,0xcf,0x80,0x6b,0x68,0x4e,0x66,0xb3,0xbf,0xbc,0x28,0x32,0xe9,0x0e,0xf8
    };
    BYTE digest[32];
    BCRYPT_ALG_HANDLE alg = NULL;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    int ok = GetFileSize(f, NULL) == size && ReadFile(f, data, size, &got, NULL) && got == size;
    CloseHandle(f);
    if (!ok || BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0)) return 0;
    BCRYPT_HASH_HANDLE hash = NULL;
    ok = !BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) &&
         !BCryptHashData(hash, data, size, 0) &&
         !BCryptFinishHash(hash, digest, sizeof digest, 0) &&
         !memcmp(digest, expected, sizeof digest);
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

/* Generate one short track on the CPU. SDL owns a copy once queued. */
enum { TRACK_FRAMES = 8 * XB_AUDIO_RATE };
static SDL_AudioDeviceID boot_audio(float volume, int16_t **track)
{
    SDL_AudioSpec format = {0};
    format.freq = XB_AUDIO_RATE;
    format.format = AUDIO_S16SYS;
    format.channels = 2;
    format.samples = 512;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) return 0;
    SDL_AudioDeviceID device = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
    size_t bytes = xb_audio_size();
    void *work = HeapAlloc(pool, 0, bytes);
    const int frames = TRACK_FRAMES;
    int16_t *pcm = HeapAlloc(pool, 0, 4 * frames);
    if (device && work && pcm && xb_audio_init(S, work, bytes) == XB_OK &&
            xb_audio(S, pcm, frames) == XB_OK) {
        for (int i = 0; i < frames * 2; ++i) pcm[i] = (int16_t)(pcm[i] * volume);
        if (!SDL_QueueAudio(device, pcm, frames * 4)) {
            *track = pcm;
            return device;
        }
    }
    if (device) SDL_CloseAudioDevice(device);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return 0;
}

int amped_native_boot(SDL_Window *window, HWND parent, const WCHAR *path, int (*pad_start)(void))
{
    RECT r;
    int rc = -1, skip = 0, frames = 0;
    HWND child = NULL;
    HDC dc = NULL;
    HGLRC gl = NULL;
    SDL_AudioDeviceID audio = 0;
    int cursor = SDL_ShowCursor(SDL_QUERY);
    DWORD setup = GetTickCount();
    pool = HeapCreate(0, 0, 0);
    if (!pool) return -1;
    const DWORD size = 72224;
    BYTE *data = HeapAlloc(pool, 0, size);
    if (!data || !read_scene(path, data, size)) {
        report("Scene pack does not match the supported version");
        goto cleanup;
    }
    if (!GetClientRect(parent, &r) || !r.right || !r.bottom) goto cleanup;
    WNDCLASSW cls = {0};
    cls.style = CS_OWNDC;
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpszClassName = L"AMPEDUPIntroGL";
    if (!RegisterClassW(&cls)) goto cleanup;
    child = CreateWindowExW(0, cls.lpszClassName, NULL, WS_CHILD | WS_DISABLED | WS_VISIBLE,
        0, 0, r.right, r.bottom, parent, NULL, cls.hInstance, NULL);
    if (!child || !(dc = GetDC(child))) goto cleanup;
    PIXELFORMATDESCRIPTOR fmt = {0};
    fmt.nSize = sizeof fmt;
    fmt.nVersion = 1;
    fmt.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    fmt.iPixelType = PFD_TYPE_RGBA;
    fmt.cColorBits = 32;
    int index = ChoosePixelFormat(dc, &fmt);
    if (!index || !SetPixelFormat(dc, index, &fmt)) goto cleanup;
    gl = wglCreateContext(dc);
    if (!gl || !wglMakeCurrent(dc, gl)) goto cleanup;
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if (major < 4 || (major == 4 && minor < 3) || !load_boot_gl()) goto cleanup;
    xbr_log_cb = report;
    int rows = r.bottom < r.right * 3 / 4 ? r.bottom : r.right * 3 / 4;
    /* A 2x render on smaller windows smooths the edges of the lettering. */
    if (rows <= 1080 && xbox_SettingValue(XS_GRAPHICS_RENDER_SCALE) >= 2 &&
            !xbox_SettingValue(XS_AMPED_POTATO_MODE)) rows *= 2;
    xbr_set_resolution(rows);
    if (xbr_init(data, size, 0) || glGetError()) goto cleanup;
    /* Exercise shaders once before starting the clock or audio. */
    xbr_render(0);
    if (glGetError()) goto cleanup;
    const char *driver = getenv("SDL_AUDIODRIVER");
    float volume = (float)xbox_SettingValue(XS_AUDIO_VOLUME);
    int silent = volume <= 0 || xbox_SettingValue(XS_AUDIO_MUTE) || (driver && !_stricmp(driver, "dummy"));
    int16_t *track = NULL;
    if (!silent) audio = boot_audio(volume, &track);
    int sw, sh;
    xbr_screen_size(&sw, &sh);
    XR_NOTICE("[STARTUP] native %dx%d audio=%u muted=%d setup=%lu ms\n", sw, sh, !!audio, silent,
              (unsigned long)(GetTickCount() - setup));
    SDL_ShowCursor(SDL_DISABLE);
    const Uint64 frequency = SDL_GetPerformanceFrequency();
    const Uint64 start = SDL_GetPerformanceCounter();
    Uint64 next = 0;
    int paused = 1;
    rc = 0;
    while (!xbr_done()) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT || (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE))
                rc = 1;
            if (ev.type == SDL_KEYDOWN && !ev.key.repeat && (ev.key.keysym.sym == SDLK_RETURN ||
                ev.key.keysym.sym == SDLK_KP_ENTER || ev.key.keysym.sym == SDLK_ESCAPE)) skip = 1;
            if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED &&
                    GetClientRect(parent, &r) && r.right && r.bottom)
                MoveWindow(child, 0, 0, r.right, r.bottom, TRUE);
        }
        int focus = SDL_GetKeyboardFocus() == window;
        if (focus && pad_start()) skip = 1;
        if (rc || skip) break;
        const Uint64 elapsed = SDL_GetPerformanceCounter() - start;
        DWORD tick = (DWORD)(elapsed * 1000 / frequency);
        if (tick >= 10500) break;
        int bg = !focus && xbox_SettingValue(XS_AUDIO_MUTE_BG);
        if (audio && bg != paused) {
            if (!bg && tick > 0) {
                /* On focus return, resume at the same time as the picture. */
                Uint32 offset = (tick > 8000 ? 8000 : tick) * (XB_AUDIO_RATE / 1000u);
                SDL_ClearQueuedAudio(audio);
                SDL_QueueAudio(audio, track + offset * 2, (TRACK_FRAMES - offset) * 4);
            }
            SDL_PauseAudioDevice(audio, bg);
            paused = bg;
        }
        if (elapsed < next) { SDL_Delay(1); continue; }
        next = (elapsed * 60 / frequency + 1) * frequency / 60 + 1;
        if (frames) xbr_render(tick);
        if (r.bottom && r.right) {
            glViewport(0, 0, r.right, r.bottom);
            glColorMask(1,1,1,1);
            glClearColor(0,0,0,1);
            glClear(GL_COLOR_BUFFER_BIT);
            float ratio = (float)r.right / r.bottom;
            const float ar = 4.0f / 3.0f;
            xbr_present(0, 0, 0, ratio > ar ? ar/ratio : 1, ratio < ar ? ratio/ar : 1,
                        0, ratio, 0.00001f);
            if (glGetError() || !SwapBuffers(dc)) { rc = -1; break; }
        }
        ++frames;
    }
    XR_NOTICE("[STARTUP] native %s frames=%d elapsed=%lu ms\n",
              rc < 0 ? "failed" : rc ? "closed" : skip ? "skipped" : xbr_done() ? "finished" : "timeout",
              frames, (unsigned long)((SDL_GetPerformanceCounter() - start) * 1000 / frequency));
cleanup:
    if (audio) { SDL_CloseAudioDevice(audio); SDL_QuitSubSystem(SDL_INIT_AUDIO); }
    if (gl) { wglMakeCurrent(NULL, NULL); wglDeleteContext(gl); }
    if (dc) ReleaseDC(child, dc);
    if (child) DestroyWindow(child);
    UnregisterClassW(L"AMPEDUPIntroGL", GetModuleHandleW(NULL));
    if (cursor >= 0) SDL_ShowCursor(cursor);
    HeapDestroy(pool);
    pool = NULL;
    return rc;
}
