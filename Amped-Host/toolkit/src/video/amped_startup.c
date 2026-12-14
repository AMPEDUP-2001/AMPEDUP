/* Optional private startup.mp4, next to the active settings file.
 * The player draws to a short-lived child of the game window. This keeps
 * the native Vulkan surface clear of any previous Direct3D presenter. */
#define COBJMACROS
#include <windows.h>
#include <xinput.h>
#include <mfidl.h>
#include <evr.h>
#include <initguid.h>
#include <mfplay.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include "xbox_settings.h"

/* MFPlay's default callback runs on this thread as SDL pumps messages.
 * A process-lifetime callback cannot dangle if closing during async open. */
static struct {
    IMFPMediaPlayerCallback callback;
    LONG refs;
    HRESULT error;
    int closed, ready, ended, audio;
} movie;

static ULONG STDMETHODCALLTYPE retain(IMFPMediaPlayerCallback *self)
{
    (void)self;
    return InterlockedIncrement(&movie.refs);
}

static ULONG STDMETHODCALLTYPE release(IMFPMediaPlayerCallback *self)
{
    (void)self;
    return InterlockedDecrement(&movie.refs);
}

static HRESULT STDMETHODCALLTYPE query(IMFPMediaPlayerCallback *self, REFIID id, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(id, &IID_IUnknown) && !IsEqualIID(id, &IID_IMFPMediaPlayerCallback))
        return E_NOINTERFACE;
    *out = self;
    retain(self);
    return S_OK;
}

static void STDMETHODCALLTYPE notify(IMFPMediaPlayerCallback *self, MFP_EVENT_HEADER *event)
{
    (void)self;
    if (movie.closed || FAILED(movie.error)) return;
    if (FAILED(event->hrEvent) || event->eEventType == MFP_EVENT_TYPE_ERROR) {
        movie.error = FAILED(event->hrEvent) ? event->hrEvent : E_FAIL;
    } else if (event->eEventType == MFP_EVENT_TYPE_MEDIAITEM_CREATED) {
        IMFPMediaItem *item = ((MFP_MEDIAITEM_CREATED_EVENT *)event)->pMediaItem;
        BOOL present, selected;
        if (!item || FAILED(IMFPMediaItem_HasVideo(item, &present, &selected)) || !present || !selected ||
            FAILED(IMFPMediaItem_HasAudio(item, &present, &selected))) {
            movie.error = E_FAIL;
            return;
        }
        movie.audio = present && selected;
        movie.error = IMFPMediaPlayer_SetMediaItem(event->pMediaPlayer, item);
    } else if (event->eEventType == MFP_EVENT_TYPE_MEDIAITEM_SET) {
        movie.ready = 1;
    } else if (event->eEventType == MFP_EVENT_TYPE_PLAYBACK_ENDED) {
        movie.ended = 1;
    }
}

static int startup_path(WCHAR *file, DWORD size, const WCHAR *leaf)
{
    const char *path = xbox_SettingsPath();
    WCHAR *name = NULL;
    if (!path || !*path) return 0;
    /* Match the host's narrow CRT path encoding, including relative paths. */
    WCHAR settings[1024];
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, settings, ARRAYSIZE(settings))) return 0;
    DWORD n = GetFullPathNameW(settings, size, file, &name);
    if (!n || n >= size || !name || (name - file) + wcslen(leaf) >= size) return 0;
    wcscpy(name, leaf);
    DWORD attrs = GetFileAttributesW(file);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static int start_pressed(void)
{
    static DWORD check_after[XUSER_MAX_COUNT];
    DWORD now = GetTickCount();
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        if (check_after[i] && (LONG)(now - check_after[i]) < 0) continue;
        XINPUT_STATE state;
        if (XInputGetState(i, &state) == ERROR_SUCCESS) {
            check_after[i] = 0;
            if (state.Gamepad.wButtons & XINPUT_GAMEPAD_START) return 1;
        } else {
            check_after[i] = now + 500;
        }
    }
    return 0;
}

/* Return nonzero only if the player closed the game. Missing media or
 * missing Windows media components must always fall through to the game. */
int amped_startup_movie(SDL_Window *window)
{
    WCHAR file[2048];
    const char *skip = getenv("AMPED_SKIP_STARTUP");
    if (!xbox_SettingValue(XS_AMPED_STARTUP_MOVIE) || (skip && !strcmp(skip, "1"))) return 0;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) return 0;
    HWND parent = info.info.win.window;
#ifdef AMPED_NATIVE_BOOT
    if (startup_path(file, ARRAYSIZE(file), L"xboot.pak")) {
        extern int amped_native_boot(SDL_Window *, HWND, const WCHAR *, int (*)(void));
        int rc = amped_native_boot(window, parent, file, start_pressed);
        if (rc >= 0) return rc;
        XR_NOTICE("[STARTUP] native intro unavailable, trying local video\n");
    }
#endif
    if (!startup_path(file, ARRAYSIZE(file), L"startup.mp4")) {
        XR_NOTICE("[STARTUP] no startup.mp4 beside settings, continuing\n");
        return 0;
    }
    RECT rect;
    if (!GetClientRect(parent, &rect)) return 0;
    HMODULE dll = LoadLibraryExW(L"mfplay.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    typedef HRESULT (WINAPI *create_fn)(LPCWSTR, BOOL, MFP_CREATION_OPTIONS,
                                         IMFPMediaPlayerCallback *, HWND, IMFPMediaPlayer **);
    create_fn create = dll ? (create_fn)GetProcAddress(dll, "MFPCreateMediaPlayer") : NULL;
    if (!create) {
        if (dll) FreeLibrary(dll);
        XR_NOTICE("[STARTUP] Windows media playback unavailable, continuing\n");
        return 0;
    }

    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IMFPMediaPlayer *player = NULL;
    int quit = 0, skipped = 0, playing = 0, last_mute = -1;
    int cursor = SDL_ShowCursor(SDL_QUERY);
    HWND child = CreateWindowExW(0, L"STATIC", NULL, WS_CHILD | WS_VISIBLE | WS_DISABLED | SS_BLACKRECT,
                                 0, 0, rect.right, rect.bottom, parent, NULL, GetModuleHandleW(NULL), NULL);
    static IMFPMediaPlayerCallbackVtbl methods = {query, retain, release, notify};
    movie.callback.lpVtbl = &methods;
    movie.refs = 1;
    DWORD start = GetTickCount();
    if (child && (SUCCEEDED(com) || com == RPC_E_CHANGED_MODE)) {
        SDL_ShowCursor(SDL_DISABLE);
        movie.error = create(NULL, FALSE, MFP_OPTION_NONE, &movie.callback, child, &player);
        if (SUCCEEDED(movie.error))
            movie.error = IMFPMediaPlayer_CreateMediaItemFromURL(player, file, FALSE, 0, NULL);
    } else movie.error = E_FAIL;

    const double volume = xbox_SettingValue(XS_AUDIO_VOLUME);
    const char *driver = getenv("SDL_AUDIODRIVER");
    const int silent = !volume || xbox_SettingValue(XS_AUDIO_MUTE) || (driver && !stricmp(driver, "dummy"));
    while (SUCCEEDED(movie.error) && !movie.ended && GetTickCount() - start < (playing ? 15000u : 4000u)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT || (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE))
                quit = 1;
            if (ev.type == SDL_KEYDOWN && !ev.key.repeat && (ev.key.keysym.sym == SDLK_RETURN ||
                ev.key.keysym.sym == SDLK_KP_ENTER || ev.key.keysym.sym == SDLK_ESCAPE)) skipped = 1;
            if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED &&
                GetClientRect(parent, &rect) && rect.right && rect.bottom) {
                MoveWindow(child, 0, 0, rect.right, rect.bottom, TRUE);
                if (playing) IMFPMediaPlayer_UpdateVideo(player);
            }
        }
        int focus = SDL_GetKeyboardFocus() == window;
        if (focus && start_pressed()) skipped = 1;
        if (quit || skipped || movie.ended || FAILED(movie.error)) break;
        if (movie.ready) {
            int mute = silent || (!focus && xbox_SettingValue(XS_AUDIO_MUTE_BG));
            if (movie.audio && last_mute != mute) {
                movie.error = IMFPMediaPlayer_SetMute(player, mute);
                if (SUCCEEDED(movie.error) && !mute)
                    movie.error = IMFPMediaPlayer_SetVolume(player, (float)volume);
                if (FAILED(movie.error)) break;
                last_mute = mute;
            }
            if (!playing) {
                /* MFPlay preserves the source aspect ratio by default. */
                movie.error = IMFPMediaPlayer_Play(player);
                if (FAILED(movie.error)) break;
                playing = 1;
                XR_NOTICE("[STARTUP] playing startup.mp4 audio=%d muted=%d\n", movie.audio, mute);
            }
        }
        SDL_Delay(8);
    }

    movie.closed = 1;
    if (player) {
        IMFPMediaPlayer_Shutdown(player);
        IMFPMediaPlayer_Release(player);
    }
    if (child) DestroyWindow(child);
    if (cursor >= 0) SDL_ShowCursor(cursor);
    if (SUCCEEDED(com)) CoUninitialize();
    FreeLibrary(dll);
    XR_NOTICE("[STARTUP] %s after %lu ms (0x%08lx)\n", quit ? "closed" : skipped ? "skipped" :
              FAILED(movie.error) ? "unavailable" : movie.ended ? "finished" : "timed out",
              (unsigned long)(GetTickCount() - start), (unsigned long)movie.error);
    return quit;
}
