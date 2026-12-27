/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "ui.h"
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command, int show)
{
    int argc = 0, i, result = 1;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    char **argv = wide ? calloc((size_t)argc + 1u, sizeof(*argv)) : NULL;
    (void)instance;
    (void)previous;
    (void)command;
    (void)show;
    if (!argv) {
        if (wide) LocalFree(wide);
        return 1;
    }
    for (i = 0; i < argc; ++i) {
        int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        if (size <= 0 || !(argv[i] = malloc((size_t)size)) || !WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, argv[i], size, NULL, NULL)) goto done;
    }
    result = cxdebugger_ui_main(argc, argv, XXWIDGETS_BACKEND_NATIVE);
done:
    for (i = 0; i < argc; ++i) free(argv[i]);
    free(argv);
    LocalFree(wide);
    return result;
}
#else
int main(int argc, char **argv)
{
    return cxdebugger_ui_main(argc, argv, XXWIDGETS_BACKEND_NATIVE);
}
#endif
