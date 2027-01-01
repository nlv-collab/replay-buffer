// QA fixture: a borderless fullscreen window on the primary monitor with an
// animated scene, used to exercise the foreground detector and capture path.
#include <windows.h>
#include <cstdio>
#include <string>

namespace {
int g_frame = 0;
void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(20, 40, 80));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    int x = (g_frame * 12) % (w > 200 ? w - 200 : 1);
    RECT bar{x, h / 3, x + 200, h / 3 + 150};
    HBRUSH b = CreateSolidBrush(RGB(240, 180, 40));
    FillRect(dc, &bar, b);
    DeleteObject(b);
    wchar_t text[64];
    swprintf(text, 64, L"FRAME %d", g_frame);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutW(dc, 40, 40, text, static_cast<int>(wcslen(text)));
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == 2) {
                SwitchToThisWindow(hwnd, TRUE);
                SetForegroundWindow(hwnd);
                return 0;
            }
            g_frame++;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT:
            paint(hwnd);
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int) {
    SetProcessDPIAware();
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = proc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GameFixtureWnd";
    RegisterClassExW(&wc);
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"GameFixture", WS_POPUP | WS_VISIBLE, x, y, w, h,
                                nullptr, nullptr, hi, nullptr);
    SetTimer(hwnd, 1, 16, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    SwitchToThisWindow(hwnd, TRUE);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);
    SetTimer(hwnd, 2, 200, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
