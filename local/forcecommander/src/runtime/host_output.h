#pragma once

#include <windows.h>

#define FOCOM_SPLASH_DLGPROC 0x00401770u

const RECT* host_output_rect(void);
void host_clear_bars(HDC dc, RECT client, RECT view);
void host_center_output(int* x, int* y, int* width, int* height);
int host_fit_game_window(void);
RECT host_fit_viewport(RECT area, int width, int height);
void host_limit_output(HWND window, WINDOWPOS* placement);
void host_check_display_change(void);
void host_capture_loading_window(HWND window);
void host_capture_movie_frame(const char* path);
void host_begin_movie_worker(void);
void host_end_movie_worker(void);
DWORD host_wait_for_worker(HANDLE handle, DWORD timeout);
