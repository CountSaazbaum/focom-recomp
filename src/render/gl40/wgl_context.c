#define WIN32_LEAN_AND_MEAN
#include "wgl_context.h"
#include <GL/gl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct focom_wgl_context {
    HWND window;
    HDC dc;
    HGLRC core;
    DWORD thread;
    HWND configured;
};

static int restore_context(HDC dc, HGLRC context) {
    if (wglGetCurrentContext() == context || wglMakeCurrent(dc, context)) return 1;
    fputs("[gl40] Failed to restore the previous context\n", stderr);
    wglMakeCurrent(NULL, NULL);
    return 0;
}

void focom_wgl_destroy(focom_wgl_context* context) {
    if (!context || context->thread != GetCurrentThreadId()) return;
    if (context->core) wglDeleteContext(context->core);
    if (context->dc) ReleaseDC(context->window, context->dc);
    if (context->window) DestroyWindow(context->window);
    free(context);
}

PROC focom_wgl_proc(const char* name) {
    PROC proc = wglGetProcAddress(name);
    if ((uintptr_t)proc <= 3 || (uintptr_t)proc == UINTPTR_MAX) {
        fprintf(stderr, "[gl40] Entry point unavailable: %s\n", name);
        return NULL;
    }
    return proc;
}

focom_wgl_context* focom_wgl_create(void) {
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW cls = {0};
    cls.style = CS_OWNDC;
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = instance;
    cls.lpszClassName = L"FocomGL40Offscreen";
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        fprintf(stderr, "[gl40] RegisterClassW failed: %lu\n", GetLastError());
        return NULL;
    }
    focom_wgl_context* context = calloc(1, sizeof *context);
    if (!context) return NULL;
    context->thread = GetCurrentThreadId();
    HGLRC previous = wglGetCurrentContext();
    HDC previous_dc = wglGetCurrentDC();
    context->window = CreateWindowExW(0, cls.lpszClassName, L"", WS_POPUP,
                                  0, 0, 8, 4, NULL, NULL, instance, NULL);
    HDC dc = context->dc = context->window ? GetDC(context->window) : NULL;
    PIXELFORMATDESCRIPTOR request = {0};
    request.nSize = sizeof request;
    request.nVersion = 1;
    request.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    request.iPixelType = PFD_TYPE_RGBA;
    request.cColorBits = 24;
    HGLRC bootstrap = NULL;
    int ready = 0;
    const char* failed = "CreateWindowExW/GetDC";
    if (!dc) goto cleanup;
    failed = "ChoosePixelFormat/SetPixelFormat";
    int format = ChoosePixelFormat(dc, &request);
    if (!format || !SetPixelFormat(dc, format, &request)) goto cleanup;
    failed = "wglCreateContext/wglMakeCurrent";
    bootstrap = wglCreateContext(dc);
    if (!bootstrap || !wglMakeCurrent(dc, bootstrap)) goto cleanup;
    failed = "wglCreateContextAttribsARB";
    typedef HGLRC (WINAPI *create_core_fn)(HDC, HGLRC, const int*);
    create_core_fn create_core = (create_core_fn)focom_wgl_proc(failed);
    const int attributes[] = {0x2091, 4, 0x2092, 0, 0x9126, 1, 0};
    if (!create_core || !(context->core = create_core(dc, NULL, attributes))) goto cleanup;
    failed = "wglMakeCurrent (core)";
    if (!wglMakeCurrent(dc, context->core)) goto cleanup;
    failed = NULL;

    GLint major = 0, minor = 0, profile = 0;
    glGetIntegerv(0x821B, &major);   /* GL_MAJOR_VERSION */
    glGetIntegerv(0x821C, &minor);   /* GL_MINOR_VERSION */
    glGetIntegerv(0x9126, &profile); /* GL_CONTEXT_PROFILE_MASK */
    if (major < 4 || !(profile & 1)) {
        fputs("[gl40] OpenGL 4.0 Core or newer required\n", stderr);
    } else {
        fprintf(stderr, "[gl40] OpenGL %d.%d Core, %s / %s, GLSL %s\n", major, minor,
                glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(0x8B8C));
        /* The Ivy Bridge driver can leave the separate movie GL context
           black. Use the existing GDI movie presenter on that adapter only. */
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        if (renderer && strstr(renderer, "Intel") && strstr(renderer, "HD Graphics 4000") &&
            !getenv("FOCOM_MOVIE_GDI")) {
            _putenv_s("FOCOM_MOVIE_GDI", "1");
            fprintf(stderr, "[smush] Intel HD Graphics 4000: using GDI for movies\n");
        }
        ready = 1;
    }
cleanup:
    if (failed) fprintf(stderr, "[gl40] %s failed (Win32 error %lu)\n", failed, GetLastError());
    if (!restore_context(previous_dc, previous)) ready = 0;
    if (bootstrap) wglDeleteContext(bootstrap);
    if (ready) return context;
    focom_wgl_destroy(context);
    return NULL;
}

int focom_wgl_call(focom_wgl_context* context, int (*draw)(void*), void* userdata) {
    if (!context || context->thread != GetCurrentThreadId()) return 0;
    HGLRC previous = wglGetCurrentContext();
    HDC previous_dc = wglGetCurrentDC();
    if (!wglMakeCurrent(context->dc, context->core)) {
        fprintf(stderr, "[gl40] Could not activate private context (Win32 error %lu)\n", GetLastError());
        return 0;
    }
    int result = draw(userdata);
    return restore_context(previous_dc, previous) && result;
}

int focom_wgl_run(int (*draw)(void*), void* userdata) {
    focom_wgl_context* context = focom_wgl_create();
    int result = focom_wgl_call(context, draw, userdata);
    focom_wgl_destroy(context);
    return result;
}

/* Only the dedicated child receives a pixel format. Game dialogs, movies and
 * the legacy GDI fallback still own the untouched parent window. */
int focom_wgl_present(focom_wgl_context* context, HWND window, double* swap_ms, int (*draw)(void*), void* userdata) {
    if (!context || context->thread != GetCurrentThreadId() || !IsWindow(window)) return 0;
    HDC dc = GetDC(window);
    if (!dc) return 0;
    HGLRC old = wglGetCurrentContext();
    HDC previous = wglGetCurrentDC();
    int format = GetPixelFormat(context->dc);
    int ok = 0;
    if (!GetPixelFormat(dc)) {
        PIXELFORMATDESCRIPTOR descriptor;
        if (!DescribePixelFormat(dc,format,sizeof descriptor,&descriptor) ||
            !(descriptor.dwFlags & PFD_DOUBLEBUFFER) || !SetPixelFormat(dc,format,&descriptor)) goto done;
    }
    if (GetPixelFormat(dc) != format || !wglMakeCurrent(dc,context->core)) goto done;
    if (context->configured != window) {
        const char* interval = getenv("FOCOM_SWAP_INTERVAL");
        if (interval && (!strcmp(interval,"0") || !strcmp(interval,"1"))) {
            typedef BOOL (WINAPI *set_interval)(int);
            set_interval set = (set_interval)focom_wgl_proc("wglSwapIntervalEXT");
            if (set && set(*interval-'0')) fprintf(stderr,"[render] Swap interval %s\n",interval);
        }
        context->configured = window;
    }
    if (draw(userdata)) {
        LARGE_INTEGER start={0}, end, hz={0};
        if (swap_ms) {
            QueryPerformanceFrequency(&hz);
            QueryPerformanceCounter(&start);
        }
        ok = SwapBuffers(dc);
        if (swap_ms) {
            QueryPerformanceCounter(&end);
            *swap_ms = (end.QuadPart-start.QuadPart)*1000.0/hz.QuadPart;
        }
    }
    if (!restore_context(previous,old)) ok = 0;
done:
    ReleaseDC(window,dc);
    return ok;
}
