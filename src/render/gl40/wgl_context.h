#ifndef FOCOM_WGL_CONTEXT_H
#define FOCOM_WGL_CONTEXT_H

#include <windows.h>

typedef struct focom_wgl_context focom_wgl_context;

/* A private context and its hidden window belong to the creating thread. */
focom_wgl_context* focom_wgl_create(void);
void focom_wgl_destroy(focom_wgl_context* context);
int focom_wgl_present(focom_wgl_context* context, HWND window, double* swap_ms, int (*draw)(void*), void* userdata);
int focom_wgl_call(focom_wgl_context* context, int (*draw)(void*), void* userdata);

/* Run with a private hidden OpenGL 4.0+ Core context on the calling thread.
 * The callback returns nonzero on success. Resources live until it returns. */
int focom_wgl_run(int (*draw)(void*), void* userdata);
PROC focom_wgl_proc(const char* name);

#endif
