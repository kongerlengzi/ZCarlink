#include "ui_main.h"
#include "ce_ws2_dyn.h"
#include "ce_vec_ui.h"
#include "adb_usb.h"

/*
 * WinCE 6.0 优化版车载中控 UI:
 *   - 复用 RGB565 DIBSection 双缓冲绘制待机/设置页，彻底消除闪烁且 0 额外显存
 *   - 一次性缓存全部 GDI 画刷与系统 ROM 字体，杜绝高频绘制时的 GDI 句柄抖动
 *   - 支持车机端触控设置页 (修改帧率/音频/悬浮条/ICCOA/全屏并保存至 zcarlink.ini)
 *   - 投屏模式支持脏矩形局部刷新 + 可折叠 14px 极窄悬浮拉手 + 16ms 触控节流
 */

static CE_APP_UI *g_ui = NULL;

/* 小屏自适应: 所有纵向布局按 480 基准等比缩放 (兼容 480x272 / 800x480 / 1024x600) */
static int g_ui_h = 480;
static int Y(int v) { return (v * g_ui_h) / 480; }
static void ui_restore_taskbar(void);

/* ===================== 界面语言 (默认中文) =====================
 * 中文需要车机 ROM 内有中文字体 (宋体/黑体等)；也可把任意中文 TTF 命名为
 * zcarlink_font.ttf 放到 exe 同目录。找不到中文字体时自动回退英文，避免显示成方框。 */
static int   g_lang_zh = 0;
static WCHAR g_cjk_face[LF_FACESIZE];
#define TX(en, zh) (g_lang_zh ? (zh) : (en))

typedef struct { const char *en; const WCHAR *zh; } UI_TR;
static const UI_TR g_tr[] = {
    { "USB ADB: Waiting for phone (Enable USB Debugging)", L"等待手机接入（请打开手机 USB 调试）" },
    { "USB ADB: Handshaking with phone...",                L"正在与手机建立 USB 连接..." },
    { "USB ADB: Authorized - Open ZCarlink+ USB mode",     L"手机已授权，请在手机 ZCarlink+ 点【USB ADB 直连投屏】" },
    { "USB ADB: Tap 'Allow USB Debugging' on phone!",      L"请在手机弹窗中点【允许 USB 调试】" },
    { "USB ADB: Tunnel Connected (Streaming)",             L"USB 通道已建立，正在等待手机画面..." },
    { "USB ADB: Tunnel Ready - Waiting for Stream",        L"USB 通道已建立，正在等待手机画面..." },
    { "USB ADB Ready - Tap 'USB ADB' in ZCarlink+ on phone", L"USB 已就绪，请在手机 ZCarlink+ 点【USB ADB 直连投屏】" },
    { "USB ADB: Phone not attached to driver - replug USB", L"驱动未接管手机：请拔下手机 USB 线，2 秒后重新插上" },
    { "ZCarlink Connected (Android 10-17)",                L"手机已连接" },
    { "Waiting for phone...",                              L"等待手机连接..." },
    { "Ready - Waiting for Phone",                         L"就绪，等待手机连接" },
    { "Config saved to zcarlink.ini",                      L"设置已保存" },
    { "Config updated in memory",                          L"设置已更新（未能写入文件）" },
    { "IP & RAM refreshed",                                L"状态已刷新" },
    { "No Chinese font on this unit - English UI",         L"未找到中文字体，已切换英文" },
    { "Waiting Wi-Fi / USB-ADB",                           L"等待 Wi-Fi / USB 连接" },
    { 0, 0 }
};

/* 状态/提示文本翻译: 已知英文 -> 中文；未知文本按 ASCII 原样显示 */
static void ui_tr(const char *s, WCHAR *out, int n) {
    int i;
    if (g_lang_zh) {
        for (i = 0; g_tr[i].en; i++) {
            if (strcmp(s, g_tr[i].en) == 0) {
                const WCHAR *z = g_tr[i].zh;
                int k = 0;
                while (z[k] && k < n - 1) { out[k] = z[k]; k++; }
                out[k] = 0;
                return;
            }
        }
    }
    for (i = 0; s[i] && i < n - 1; i++) out[i] = (WCHAR)(uint8_t)s[i];
    out[i] = 0;
}

typedef int (WINAPI *PFN_EnumFontFamiliesW)(HDC, LPCWSTR, FONTENUMPROC, LPARAM);
typedef int (WINAPI *PFN_AddFontResourceW)(LPCWSTR);

static int ui_wcs_eq(const WCHAR *a, const WCHAR *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

static int CALLBACK ui_cjk_enum_proc(const LOGFONT *lf, const TEXTMETRIC *tm, DWORD type, LPARAM lp) {
    static const WCHAR *names[] = {
        L"SimSun", L"\x5B8B\x4F53", L"NSimSun", L"\x65B0\x5B8B\x4F53", L"SimHei", L"\x9ED1\x4F53",
        L"Microsoft YaHei", L"\x5FAE\x8F6F\x96C5\x9ED1", L"MS Song", L"Arial Unicode MS",
        L"DFHei", L"MingLiU", L"PMingLiU", L"Droid Sans Fallback", L"WenQuanYi Micro Hei", 0
    };
    int *found = (int *)lp;
    int i, hit = 0;
    (void)tm; (void)type;
    if (lf->lfCharSet == GB2312_CHARSET || lf->lfCharSet == CHINESEBIG5_CHARSET) hit = 1;
    for (i = 0; !hit && names[i]; i++) if (ui_wcs_eq(lf->lfFaceName, names[i])) hit = 1;
    if (hit) {
        for (i = 0; i < LF_FACESIZE - 1 && lf->lfFaceName[i]; i++) g_cjk_face[i] = lf->lfFaceName[i];
        g_cjk_face[i] = 0;
        *found = 1;
        return 0; /* 停止枚举 */
    }
    return 1;
}

static int ui_find_cjk_font(void) {
    HMODULE h = LoadLibraryW(L"coredll.dll");
    PFN_EnumFontFamiliesW pEnum = NULL;
    PFN_AddFontResourceW  pAdd = NULL;
    WCHAR path[260];
    WCHAR *slash;
    int found = 0;
    HDC dc;
    if (!h) return 0;
    pEnum = (PFN_EnumFontFamiliesW)GetProcAddressW(h, L"EnumFontFamiliesW");
    pAdd  = (PFN_AddFontResourceW)GetProcAddressW(h, L"AddFontResourceW");
    /* 用户可在 exe 同目录放 zcarlink_font.ttf / .ttc 提供中文字体 */
    if (pAdd && GetModuleFileNameW(NULL, path, 240) > 0 && (slash = wcsrchr(path, L'\\')) != NULL) {
        wcscpy(slash + 1, L"zcarlink_font.ttf");
        if (pAdd(path) > 0) ce_boot_log("UI: loaded zcarlink_font.ttf");
        wcscpy(slash + 1, L"zcarlink_font.ttc");
        if (pAdd(path) > 0) ce_boot_log("UI: loaded zcarlink_font.ttc");
    }
    g_cjk_face[0] = 0;
    if (pEnum) {
        dc = GetDC(NULL);
        if (dc) {
            pEnum(dc, NULL, (FONTENUMPROC)ui_cjk_enum_proc, (LPARAM)&found);
            ReleaseDC(NULL, dc);
        }
    }
    FreeLibrary(h);
    {
        char m[96];
        int i;
        char face[40];
        for (i = 0; i < 39 && g_cjk_face[i]; i++) face[i] = (g_cjk_face[i] < 128) ? (char)g_cjk_face[i] : '#';
        face[i] = 0;
        sprintf(m, "UI: Chinese font %s %s", found ? "found:" : "NOT found", face);
        ce_boot_log(m);
    }
    return found;
}

static void get_local_ip_str(char *out, size_t max_len) {
#ifdef ZCARLINK_NO_WIFI
    adb_get_global_status(out, max_len);
#else
    char host[64];
    struct hostent *he;
    size_t pos = 0;
    int i;

    out[0] = '\0';
    if (!ce_ws2_is_ready()) {
        adb_get_global_status(out, max_len);
        return;
    }
    if (g_ws2.pgethostname && g_ws2.pgethostbyname &&
        g_ws2.pgethostname(host, sizeof(host)) == 0) {
        he = g_ws2.pgethostbyname(host);
        if (he && he->h_addr_list) {
            for (i = 0; he->h_addr_list[i] != NULL && i < 3; i++) {
                uint32_t addr_net;
                char ip[32];
                size_t len;
                memcpy(&addr_net, he->h_addr_list[i], 4);
                ce_ipv4_to_str(addr_net, ip, sizeof(ip));
                if (strcmp(ip, "127.0.0.1") == 0) continue;
                len = strlen(ip);
                if (pos > 0 && pos + 3 < max_len) {
                    strcpy(out + pos, " / ");
                    pos += 3;
                }
                if (pos + len < max_len) {
                    strcpy(out + pos, ip);
                    pos += len;
                }
            }
        }
    }
    if (out[0] == '\0') {
        strncpy(out, "Waiting Wi-Fi / USB-ADB", max_len - 1);
        out[max_len - 1] = '\0';
    }
#endif
}

static void show_toast(CE_APP_UI *ui, const char *msg) {
    if (!ui || !msg) return;
    strncpy(ui->toast_line, msg, sizeof(ui->toast_line) - 1);
    ui->toast_line[sizeof(ui->toast_line) - 1] = '\0';
    ui->toast_until_tick = GetTickCount() + 2500;
}

static void init_gdi_cache(CE_APP_UI *ui) {
    LOGFONTW lf;
    /* 2026 极简现代车载深色体系 (深空黑底 + 悬浮深岩卡 + 1px 细腻描边 + 高饱和功能色) */
    ui->br_bg       = CreateSolidBrush(RGB(9, 13, 22));
    ui->br_topbar   = CreateSolidBrush(RGB(15, 22, 36));
    ui->br_card     = CreateSolidBrush(RGB(16, 24, 38));
    ui->br_card_alt = CreateSolidBrush(RGB(30, 41, 59));
    ui->br_blue     = CreateSolidBrush(RGB(37, 99, 235));
    ui->br_green    = CreateSolidBrush(RGB(5, 150, 105));
    ui->br_amber    = CreateSolidBrush(RGB(217, 119, 6));
    ui->br_red      = CreateSolidBrush(RGB(225, 29, 72));
    ui->br_sidebar  = CreateSolidBrush(RGB(14, 21, 34));
    ui->br_white    = CreateSolidBrush(RGB(248, 250, 252));
    ui->br_border   = CreateSolidBrush(RGB(42, 58, 86));

    /* 仅使用 WinCE 6 系统 ROM 内置字体；关闭 NSimSun 灰边模糊抗锯齿，点阵字形对齐 P1 原车锐利清晰度 */
    memset(&lf, 0, sizeof(lf));
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = 3; /* NONANTIALIASED_QUALITY: 消除 WinCE NSimSun 灰雾毛边 */
    if (g_lang_zh && g_cjk_face[0]) {
        int i;
        lf.lfCharSet = GB2312_CHARSET;
        for (i = 0; i < LF_FACESIZE - 1 && g_cjk_face[i]; i++) lf.lfFaceName[i] = g_cjk_face[i];
    }
    lf.lfWeight  = FW_NORMAL;
    lf.lfHeight  = -((Y(22) < 14) ? 14 : Y(22));
    ui->font_title = CreateFontIndirectW(&lf);

    lf.lfWeight = FW_NORMAL;
    lf.lfHeight = -((Y(16) < 12) ? 12 : Y(16));
    ui->font_body = CreateFontIndirectW(&lf);

    lf.lfHeight = -((Y(14) < 11) ? 11 : Y(14));
    ui->font_small = CreateFontIndirectW(&lf);

    lf.lfHeight = -((Y(11) < 10) ? 10 : Y(11));
    ui->font_tiny = CreateFontIndirectW(&lf);
}

void ce_ui_destroy(CE_APP_UI *ui) {
    if (!ui) return;
    ui_restore_taskbar();
    if (ui->br_bg)       { DeleteObject(ui->br_bg);       ui->br_bg = NULL; }
    if (ui->br_topbar)   { DeleteObject(ui->br_topbar);   ui->br_topbar = NULL; }
    if (ui->br_card)     { DeleteObject(ui->br_card);     ui->br_card = NULL; }
    if (ui->br_card_alt) { DeleteObject(ui->br_card_alt); ui->br_card_alt = NULL; }
    if (ui->br_blue)     { DeleteObject(ui->br_blue);     ui->br_blue = NULL; }
    if (ui->br_green)    { DeleteObject(ui->br_green);    ui->br_green = NULL; }
    if (ui->br_amber)    { DeleteObject(ui->br_amber);    ui->br_amber = NULL; }
    if (ui->br_red)      { DeleteObject(ui->br_red);      ui->br_red = NULL; }
    if (ui->br_sidebar)  { DeleteObject(ui->br_sidebar);  ui->br_sidebar = NULL; }
    if (ui->br_white)    { DeleteObject(ui->br_white);    ui->br_white = NULL; }
    if (ui->br_border)   { DeleteObject(ui->br_border);   ui->br_border = NULL; }
    if (ui->font_title)  { DeleteObject(ui->font_title);  ui->font_title = NULL; }
    if (ui->font_body)   { DeleteObject(ui->font_body);   ui->font_body = NULL; }
    if (ui->font_small)  { DeleteObject(ui->font_small);  ui->font_small = NULL; }
    if (ui->font_tiny)   { DeleteObject(ui->font_tiny);   ui->font_tiny = NULL; }
    if (ui->dock_dc) {
        if (ui->dock_old_bmp) SelectObject(ui->dock_dc, ui->dock_old_bmp);
        if (ui->dock_bmp) DeleteObject(ui->dock_bmp);
        DeleteDC(ui->dock_dc);
        ui->dock_dc = NULL; ui->dock_bmp = NULL; ui->dock_old_bmp = NULL; ui->dock_fb = NULL;
    }
}

/* 左侧停靠栏自适应宽度 (按车机物理屏宽自动调整，保证所有分辨率下 1:1 点对点直出) */
static int g_dock_w = 72;
static int g_stream_dock_w = 64;
#define CP_DOCK_W        (g_dock_w)
#define CP_STREAM_DOCK_W (g_stream_dock_w)

/* 纯 FillRect 圆角矩形 (零新增 WinCE 导入，兼容所有 WinCE 6.0 ROM，圆润 CarPlay 视觉) */
static int ui_isqrt(int n) {
    int x = n, y = (n + 1) >> 1;
    if (n <= 0) return 0;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

static void fill_round_rect(HDC hdc, int l, int t, int r, int b, int rad, HBRUSH br) {
    RECT rc;
    int w = r - l, h = b - t, i;
    if (w <= 0 || h <= 0) return;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    if (rad <= 1) {
        rc.left = l; rc.top = t; rc.right = r; rc.bottom = b;
        FillRect(hdc, &rc, br);
        return;
    }
    /* 中间主体整块一次填充 */
    rc.left = l; rc.top = t + rad; rc.right = r; rc.bottom = b - rad;
    if (rc.bottom > rc.top) FillRect(hdc, &rc, br);
    /* 上下圆角扫描线 */
    for (i = 0; i < rad; i++) {
        int dy = rad - 1 - i;
        int dx = rad - ui_isqrt(rad * rad - dy * dy);
        rc.left = l + dx; rc.right = r - dx;
        rc.top = t + i; rc.bottom = t + i + 1;
        FillRect(hdc, &rc, br);
        rc.top = b - 1 - i; rc.bottom = b - i;
        FillRect(hdc, &rc, br);
    }
}

/* 全矢量抗锯齿左侧 Dock 绘制 (直接渲染至 RGB565 画布，彻底消除锯齿毛边) */
static void draw_carplay_dock_vec(CE_VEC_CANVAS *vc, HDC hdc, int h, CE_APP_UI *ui, int dock_w) {
    RECT rc;
    SYSTEMTIME st;
    WCHAR wbuf[32];
    HFONT old_font;
    int cx = dock_w / 2;
    uint16_t c_bg      = vec_rgb(0, 0, 0);
    uint16_t c_side    = vec_rgb(14, 20, 30);
    uint16_t c_border  = vec_rgb(90, 108, 132);
    uint16_t c_card    = vec_rgb(20, 28, 42);
    uint16_t c_alt     = vec_rgb(32, 44, 64);
    uint16_t c_blue    = vec_rgb(37, 99, 235);
    uint16_t c_green   = vec_rgb(5, 150, 105);
    uint16_t c_red     = vec_rgb(225, 29, 72);
    uint16_t c_white   = vec_rgb(255, 255, 255);
    uint16_t c_sig_off = vec_rgb(58, 72, 94);
    int icon_top = Y(28);

    vec_fill_rect(vc, 0, 0, dock_w, h, c_bg);
    vec_round_card_aa(vc, 4, 6, dock_w - 4, h - 6, 16, c_side, c_border, 1);

    /* 顶部类 CarPlay 手机单/双卡信号 + 电池状态图标组 (总宽 46px: 18px 信号 + 4px 间距 + 24px 电池) */
    if (dock_w >= 56) {
        int gx = (dock_w - 46) / 2;
        int bars  = ui->is_streaming ? ui->phone_sig_bars : 0;
        int bars2 = ui->is_streaming ? ui->phone_sig2_bars : -1;
        int batt  = ui->is_streaming ? ui->phone_batt_pct : -1;
        int chg   = ui->is_streaming ? ui->phone_charging : 0;
        if (bars2 >= 0) {
            vec_icon_dual_signal_bars(vc, gx, icon_top + 12, bars, bars2, c_white, c_sig_off);
        } else {
            vec_icon_signal_bars(vc, gx, icon_top + 12, bars, c_white, c_sig_off);
        }
        vec_icon_battery(vc, gx + 22, icon_top, batt, chg, c_side);
    } else {
        /* 极窄屏 (如 480x272) 仅居中绘制紧凑电池，防止越界裁切 */
        int bx = (dock_w - 24) / 2;
        vec_icon_battery(vc, bx, icon_top,
                         ui->is_streaming ? ui->phone_batt_pct : -1,
                         ui->is_streaming ? ui->phone_charging : 0, c_side);
    }

    if (ui->is_streaming) {
        vec_round_rect_aa(vc, 9, Y(58), dock_w - 9, Y(108), 14, c_blue);
        vec_icon_nav(vc, cx, Y(83), c_white);

        vec_round_rect_aa(vc, 9, Y(116), dock_w - 9, Y(166), 14, c_red);
        vec_icon_music(vc, cx, Y(141), c_white);

        vec_round_rect_aa(vc, 9, Y(174), dock_w - 9, Y(224), 14, c_green);
        vec_icon_apps(vc, cx, Y(199), c_white);

        vec_round_rect_aa(vc, 9, Y(232), dock_w - 9, Y(280), 14, c_alt);
        vec_icon_back(vc, cx, Y(256), c_white);

        vec_round_rect_aa(vc, 9, Y(288), dock_w - 9, Y(336), 14, ui->in_settings_page ? c_blue : c_alt);
        vec_icon_settings(vc, cx, Y(312), c_white);

        vec_round_rect_aa(vc, 9, h - Y(112), dock_w - 9, h - Y(64), 14, c_alt);
        vec_icon_home_house(vc, cx, h - Y(88), c_white, c_alt);

        vec_round_rect_aa(vc, 9, h - Y(54), dock_w - 9, h - Y(12), 14, c_card);
        vec_icon_power(vc, cx, h - Y(33), c_red, c_card);
    } else {
        vec_round_rect_aa(vc, 11, Y(70), dock_w - 11, Y(126), 15, c_blue);
        vec_icon_link(vc, cx, Y(98), c_white, c_blue);

        vec_round_rect_aa(vc, 11, Y(138), dock_w - 11, Y(194), 15, c_green);
        vec_icon_settings(vc, cx, Y(166), c_white);

        vec_round_rect_aa(vc, 11, Y(206), dock_w - 11, Y(262), 15, c_alt);
        vec_icon_refresh(vc, cx, Y(234), c_white, c_alt);

        vec_round_rect_aa(vc, 11, h - Y(116), dock_w - 11, h - Y(68), 14, c_alt);
        vec_icon_home_house(vc, cx, h - Y(92), c_white, c_alt);

        vec_round_rect_aa(vc, 11, h - Y(58), dock_w - 11, h - Y(14), 14, c_red);
        vec_icon_power(vc, cx, h - Y(36), c_white, c_red);
    }

    /* 顶部极简时钟 + 手机网络制式与实时电量百分比 */
    SetBkMode(hdc, TRANSPARENT);
    old_font = (HFONT)SelectObject(hdc, ui->font_body);
    GetLocalTime(&st);
    swprintf(wbuf, L"%02d:%02d", (int)st.wHour, (int)st.wMinute);
    SetTextColor(hdc, RGB(248, 250, 252));
    rc.left = 4; rc.top = Y(8); rc.right = dock_w - 4; rc.bottom = Y(25);
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    if (dock_w >= 56 && g_ui_h >= 360 && ui->font_tiny) {
        SelectObject(hdc, ui->font_tiny);
        rc.left = 5; rc.right = dock_w - 5;
        if (ui->is_streaming) {
            rc.top = Y(42); rc.bottom = Y(55);
            if (ui->phone_batt_pct >= 0) {
                if (ui->phone_charging) {
                    SetTextColor(hdc, RGB(74, 222, 128));
                } else if (ui->phone_batt_pct <= 20) {
                    SetTextColor(hdc, RGB(248, 113, 113));
                } else {
                    SetTextColor(hdc, RGB(226, 232, 240));
                }
                if (ui->phone_net_type == 2) {
                    swprintf(wbuf, L"5G %d%%", ui->phone_batt_pct);
                } else if (ui->phone_net_type == 1) {
                    swprintf(wbuf, L"4G %d%%", ui->phone_batt_pct);
                } else if (ui->phone_net_type == 3) {
                    if (ui->phone_batt_pct < 100) swprintf(wbuf, L"WiFi %d%%", ui->phone_batt_pct);
                    else swprintf(wbuf, L"WF 100%%");
                } else {
                    swprintf(wbuf, L"%d%%", ui->phone_batt_pct);
                }
            } else {
                SetTextColor(hdc, RGB(148, 163, 184));
                swprintf(wbuf, L"%s", TX(L"USB", L"\x5DF2\x8FDE"));
            }
            DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            rc.top = Y(44); rc.bottom = Y(58);
            SetTextColor(hdc, RGB(251, 191, 36));
            DrawTextW(hdc, TX(L"WAIT", L"\x5F85\x8FDE\x63A5"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
    SelectObject(hdc, old_font);
}

static void draw_standby_dashboard(HDC hdc, int w, int h, CE_APP_UI *ui) {
    RECT rc;
    WCHAR wbuf[256];
    CE_MEM_INFO mi;
    SYSTEMTIME st;
    HFONT old_font;
    CE_VEC_CANVAS vc;
    int left_x = CP_DOCK_W + 24;
    int right_x = w - 24;
    int mid_x = (left_x + right_x) / 2;
    int card_top = Y(134);
    int card_bot = h - Y(68);
    int bar_w, used_w;
    uint16_t c_bg     = vec_rgb(0, 0, 0);
    uint16_t c_card   = vec_rgb(14, 20, 30);
    uint16_t c_alt    = vec_rgb(32, 44, 64);
    uint16_t c_border = vec_rgb(100, 116, 139);
    uint16_t c_green  = vec_rgb(5, 150, 105);
    uint16_t c_blue   = vec_rgb(37, 99, 235);
    uint16_t c_white  = vec_rgb(255, 255, 255);

    vc.fb = ui->renderer->fb_rgb565;
    vc.stride = ui->renderer->width;
    vc.w = w;
    vc.h = h;

    vec_fill_rect(&vc, 0, 0, w, h, c_bg);
    draw_carplay_dock_vec(&vc, hdc, h, ui, CP_DOCK_W);

    ce_get_mem_info(&mi);
    get_local_ip_str(ui->ip_addr_str, sizeof(ui->ip_addr_str));
    GetLocalTime(&st);

    /* 左大卡: 抗锯齿圆角描边卡片 */
    vec_round_card_aa(&vc, left_x, card_top, mid_x - 10, card_bot, 20, c_card, c_green, 2);
    {
        int c1x = (left_x + (mid_x - 10)) / 2;
        vec_round_rect_aa(&vc, c1x - 26, card_top + Y(34), c1x + 26, card_top + Y(86), 16, c_green);
        vec_icon_link(&vc, c1x, card_top + Y(60), c_white, c_green);
    }

    /* 右大卡: 系统设置与状态 */
    vec_round_card_aa(&vc, mid_x + 10, card_top, right_x, card_bot, 20, c_card, c_border, 1);
    {
        int c2x = ((mid_x + 10) + right_x) / 2;
        vec_round_rect_aa(&vc, c2x - 26, card_top + Y(34), c2x + 26, card_top + Y(86), 16, c_alt);
        vec_icon_settings(&vc, c2x, card_top + Y(60), c_white);

        bar_w = (right_x - 36) - (mid_x + 46);
        if (bar_w < 60) bar_w = 60;
        vec_round_rect_aa(&vc, mid_x + 46, card_top + Y(176), mid_x + 46 + bar_w, card_top + Y(184), 4, c_alt);
        used_w = (int)((bar_w * (int)mi.memory_load_pct) / 100);
        if (used_w > bar_w) used_w = bar_w;
        if (used_w > 4) {
            vec_round_rect_aa(&vc, mid_x + 46, card_top + Y(176), mid_x + 46 + used_w, card_top + Y(184), 4, c_green);
        }

        vec_round_rect_aa(&vc, mid_x + 46, card_bot - Y(58), right_x - 36, card_bot - Y(18), 18, c_blue);
    }

    SetBkMode(hdc, TRANSPARENT);
    old_font = (HFONT)SelectObject(hdc, ui->font_small);

    /* 顶部极简品牌栏 */
    SetTextColor(hdc, RGB(148, 163, 184));
    rc.left = left_x; rc.top = Y(16); rc.right = right_x; rc.bottom = Y(40);
    swprintf(wbuf, L"ZCarlink+ v%hs  |  %02d:%02d", ZCARLINK_VERSION_STR, (int)st.wHour, (int)st.wMinute);
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* 居中标题与状态 */
    SelectObject(hdc, ui->font_title);
    SetTextColor(hdc, RGB(248, 250, 252));
    rc.left = left_x; rc.top = Y(54); rc.right = right_x; rc.bottom = Y(86);
    DrawTextW(hdc, TX(L"Ready for Connection", L"等待手机互联"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(148, 163, 184));
    rc.top = Y(88); rc.bottom = Y(114);
    {
        WCHAR iw[96];
        ui_tr(ui->ip_addr_str, iw, 96);
        swprintf(wbuf, L"%s", iw);
    }
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* 左卡文案 (极简精炼，无冗余字样) */
    SelectObject(hdc, ui->font_title);
    SetTextColor(hdc, RGB(248, 250, 252));
    rc.left = left_x + 12; rc.top = card_top + Y(104); rc.right = mid_x - 22; rc.bottom = card_top + Y(136);
    DrawTextW(hdc, TX(L"USB CarLink", L"USB 车机互联"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(110, 231, 183));
    rc.top = card_top + Y(142); rc.bottom = card_top + Y(168);
    {
        int vw = (w > CP_STREAM_DOCK_W) ? (w - CP_STREAM_DOCK_W) : w;
        swprintf(wbuf, TX(L"%dx%d Native Adaptive HD", L"%dx%d 点对点自适应 · 高刷流畅"), vw, h);
    }
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SetTextColor(hdc, RGB(148, 163, 184));
    rc.top = card_top + Y(178); rc.bottom = card_bot - Y(18);
    DrawTextW(hdc, TX(L"Connect USB -> Open ZCarlink+ on phone", L"插线后在手机打开 ZCarlink+\n选择连接模式即可使用"),
              -1, &rc, DT_CENTER | DT_WORDBREAK);

    /* 右卡文案 */
    SelectObject(hdc, ui->font_title);
    SetTextColor(hdc, RGB(248, 250, 252));
    rc.left = mid_x + 22; rc.top = card_top + Y(104); rc.right = right_x - 12; rc.bottom = card_top + Y(136);
    DrawTextW(hdc, TX(L"Settings & Status", L"车机设置与状态"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(148, 163, 184));
    rc.top = card_top + Y(142); rc.bottom = card_top + Y(166);
    swprintf(wbuf, TX(L"RAM %lu/%lu KB  |  %d FPS", L"可用内存 %lu/%lu KB  |  %d FPS"),
             (unsigned long)mi.avail_phys_kb, (unsigned long)mi.total_phys_kb, ui->cfg->max_fps);
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = mid_x + 46; rc.top = card_bot - Y(58); rc.right = right_x - 36; rc.bottom = card_bot - Y(18);
    DrawTextW(hdc, TX(L"Open Settings", L"进入系统设置"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* 底部极简署名与 Toast */
    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(100, 116, 139));
    rc.left = left_x; rc.top = h - Y(42); rc.right = right_x; rc.bottom = h - Y(12);
    if (ui->toast_line[0] && GetTickCount() < ui->toast_until_tick) {
        WCHAR tw[96];
        ui_tr(ui->toast_line, tw, 96);
        swprintf(wbuf, L"%s", tw);
    } else {
        swprintf(wbuf, TX(L"ZCarlink+ v%hs  |  Author: %hs", L"ZCarlink+ v%hs  |  作者：%hs"),
                 ZCARLINK_VERSION_STR, ZCARLINK_AUTHOR_STR);
    }
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, old_font);
}

static void draw_setting_row_vec(CE_VEC_CANVAS *vc, HDC hdc, int lx, int y, int row_h, int w,
                                 const WCHAR *label, const WCHAR *val_text, uint16_t val_col) {
    RECT rc;
    vec_round_card_aa(vc, lx, y, w - 16, y + row_h, 10, vec_rgb(14, 20, 30), vec_rgb(71, 85, 105), 1);
    vec_round_rect_aa(vc, w - 196, y + 4, w - 24, y + row_h - 4, 8, val_col);

    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = lx + 12; rc.top = y; rc.right = w - 204; rc.bottom = y + row_h;
    DrawTextW(hdc, label, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    rc.left = w - 196; rc.top = y + 4; rc.right = w - 24; rc.bottom = y + row_h - 4;
    SetTextColor(hdc, RGB(255, 255, 255));
    DrawTextW(hdc, val_text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

#define SET_ROW_TOP(i) Y(44 + (i) * 42)
#define SET_ROW_H      Y(38)

static void draw_settings_page_buf(HDC hdc, uint16_t *fb, int stride, int w, int h, CE_APP_UI *ui) {
    RECT rc;
    WCHAR val[96];
    HFONT old_font;
    CE_VEC_CANVAS vc;
    int dock_w = ui->is_streaming ? CP_STREAM_DOCK_W : CP_DOCK_W;
    int lx = dock_w + 14;
    uint16_t c_bg     = vec_rgb(0, 0, 0);
    uint16_t c_blue   = vec_rgb(37, 99, 235);
    uint16_t c_green  = vec_rgb(5, 150, 105);
    uint16_t c_alt    = vec_rgb(32, 44, 64);
    uint16_t c_card   = vec_rgb(14, 20, 30);
    uint16_t c_border = vec_rgb(90, 108, 132);

    vc.fb = fb;
    vc.stride = stride;
    vc.w = w;
    vc.h = h;

    vec_fill_rect(&vc, 0, 0, w, h, c_bg);
    draw_carplay_dock_vec(&vc, hdc, h, ui, dock_w);

    SetBkMode(hdc, TRANSPARENT);
    old_font = (HFONT)SelectObject(hdc, ui->font_title);
    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = lx; rc.top = Y(8); rc.right = w - 16; rc.bottom = Y(38);
    DrawTextW(hdc, TX(L"ZCarlink+ Settings", L"ZCarlink+ 系统设置"), -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, ui->font_body);
    swprintf(val, L"%d FPS", ui->cfg->max_fps);
    draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(0), SET_ROW_H, w, TX(L"1. Adaptive Max FPS (20/30/45/60)", L"1. 自适应帧率上限（20/30/45/60）"), val, c_blue);

    draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(1), SET_ROW_H, w, TX(L"2. HeadUnit PCM Audio", L"2. 车机端播放手机声音"),
                         ui->cfg->enable_audio ? TX(L"ON (PCM)", L"开（车机）") : TX(L"OFF (BT Audio)", L"关（走蓝牙）"),
                         ui->cfg->enable_audio ? c_green : c_alt);

    draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(2), SET_ROW_H, w, TX(L"3. Left Dock Style", L"3. 投屏左侧停靠栏"),
                         ui->sidebar_auto_collapse ? TX(L"Collapsible", L"可折叠全屏") : TX(L"Always On", L"常驻显示"),
                         c_blue);

    {
        int hw_h264 = (ui->renderer && ce_render_has_hw_h264(ui->renderer));
        int hw_gpu  = (ui->renderer && ce_render_has_hw_gpu(ui->renderer));
        int is_fly  = (ui->renderer && ce_render_is_flyaudio(ui->renderer));
        const WCHAR *hw_val;
        uint16_t hw_col;
        if (!ui->cfg->enable_hw_decode) {
            hw_val = TX(L"OFF (SW)", L"已关闭（纯软解）");
            hw_col = c_alt;
        } else if (hw_h264 && hw_gpu) {
            hw_val = TX(L"H.264 + GPU", L"硬解 H.264 + GPU");
            hw_col = c_green;
        } else if (hw_h264) {
            hw_val = TX(L"ON (HW H.264)", L"已开启（H.264 硬解）");
            hw_col = c_green;
        } else if (hw_gpu && is_fly) {
            hw_val = TX(L"FlyAudio PowerVR", L"飞歌 PowerVR GPU");
            hw_col = c_green;
        } else if (hw_gpu) {
            hw_val = TX(L"Universal GPU", L"通用 GPU 硬件加速");
            hw_col = c_green;
        } else {
            hw_val = TX(L"Auto (SW)", L"自动（当前软解）");
            hw_col = c_blue;
        }
        draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(3), SET_ROW_H, w,
                             TX(L"4. Hardware Accel (Next Boot)", L"4. 硬件加速引擎（重启生效）"),
                             hw_val, hw_col);
    }

    draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(4), SET_ROW_H, w, TX(L"5. Fullscreen (Next Boot)", L"5. 全屏显示（重启生效）"),
                         ui->cfg->fullscreen ? TX(L"Fullscreen", L"全屏") : TX(L"Windowed", L"窗口"),
                         ui->cfg->fullscreen ? c_green : c_alt);

    draw_setting_row_vec(&vc, hdc, lx, SET_ROW_TOP(5), SET_ROW_H, w, TX(L"6. Language", L"6. 界面语言 / Language"),
                         g_lang_zh ? L"\x4E2D\x6587" : L"English", c_blue);

    /* 原音乐页蓝牙与无声排查提醒统一收纳至此 (白字说明 + 黄字排查提示) */
    vec_round_card_aa(&vc, lx, Y(302), w - 16, Y(368), 12, c_card, c_border, 1);
    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = lx + 12; rc.top = Y(308); rc.right = w - 24; rc.bottom = Y(334);
    DrawTextW(hdc, TX(L"BT A2DP Audio: Connect phone BT and switch car source to BT Music",
                      L"蓝牙 A2DP 音频：请确认手机已连原车蓝牙，并将原车音源切至「蓝牙音乐」"),
              -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    SetTextColor(hdc, RGB(251, 191, 36));
    rc.left = lx + 12; rc.top = Y(336); rc.right = w - 24; rc.bottom = Y(362);
    DrawTextW(hdc, TX(L"No sound on BT? Press car MODE/SRC -> BT Music & raise phone volume",
                      L"若蓝牙已连但无声：请按原车 MODE/SRC 切到「蓝牙音乐」，并调高手机媒体音量"),
              -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    /* 关于与版本号 */
    SetTextColor(hdc, RGB(148, 163, 184));
    rc.left = lx; rc.top = Y(374); rc.right = w - 16; rc.bottom = Y(402);
    swprintf(val, TX(L"About: ZCarlink+ v%hs  |  Author: %hs", L"关于：ZCarlink+ v%hs  |  作者：%hs"),
             ZCARLINK_VERSION_STR, ZCARLINK_AUTHOR_STR);
    DrawTextW(hdc, val, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* 高对比保存并返回按钮 */
    SelectObject(hdc, ui->font_body);
    vec_round_rect_aa(&vc, lx, h - Y(58), w - 16, h - Y(14), 14, c_blue);
    rc.left = lx; rc.top = h - Y(58); rc.right = w - 16; rc.bottom = h - Y(14);
    SetTextColor(hdc, RGB(255, 255, 255));
    DrawTextW(hdc,
              ui->is_streaming ? TX(L"Save & Return to CarLink", L"保存并返回投屏") : TX(L"Save & Back", L"保存并返回主页"),
              -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, old_font);
}

/* 退出二次确认高对比圆角弹窗 (待机态与投屏态通用，零破坏视频帧缓冲) */
static void draw_exit_confirm_overlay(HDC hdc, int w, int h, CE_APP_UI *ui) {
    RECT rc;
    HFONT old_font;
    int cx = w / 2;
    int cy = h / 2;
    int box_l = cx - 200, box_t = cy - 104, box_r = cx + 200, box_b = cy + 104;

    fill_round_rect(hdc, box_l - 2, box_t - 2, box_r + 2, box_b + 2, 18, ui->br_red);
    fill_round_rect(hdc, box_l, box_t, box_r, box_b, 16, ui->br_card);

    SetBkMode(hdc, TRANSPARENT);
    old_font = (HFONT)SelectObject(hdc, ui->font_title);
    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = box_l + 16; rc.top = box_t + 22; rc.right = box_r - 16; rc.bottom = box_t + 58;
    DrawTextW(hdc, TX(L"Exit ZCarlink+?", L"确认退出 ZCarlink+ ？"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, ui->font_small);
    SetTextColor(hdc, RGB(203, 213, 225));
    rc.top = box_t + 64; rc.bottom = box_t + 98;
    DrawTextW(hdc, TX(L"This will disconnect phone and return to car OS", L"退出后将断开手机互联并返回原车系统"),
              -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    /* 左: 取消按钮 / 右: 确认退出按钮 */
    fill_round_rect(hdc, cx - 174, cy + 22, cx - 12, cy + 78, 14, ui->br_card_alt);
    fill_round_rect(hdc, cx + 12,  cy + 22, cx + 174, cy + 78, 14, ui->br_red);

    SelectObject(hdc, ui->font_body);
    SetTextColor(hdc, RGB(255, 255, 255));
    rc.left = cx - 174; rc.top = cy + 22; rc.right = cx - 12; rc.bottom = cy + 78;
    DrawTextW(hdc, TX(L"Cancel", L"取消"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    rc.left = cx + 12; rc.top = cy + 22; rc.right = cx + 174; rc.bottom = cy + 78;
    DrawTextW(hdc, TX(L"Confirm Exit", L"确认退出"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(hdc, old_font);
}

static void handle_exit_confirm_click(CE_APP_UI *ui, int x, int y, int w, int h) {
    int cx = w / 2;
    int cy = h / 2;
    if (x >= cx + 12 && x <= cx + 174 && y >= cy + 22 && y <= cy + 78) {
        ui->confirm_exit_open = 0;
        /* 退出前先通知手机清理虚拟副屏上的高德车机等应用，彻底防止断开后高德回弹到手机主屏 */
        if (ui->is_streaming && ui->session) {
            ce_proto_send_key(ui->session, CE_KEY_DISCONNECT);
            Sleep(260);
        }
        ui->exit_requested = 1;
        PostQuitMessage(0);
        return;
    }
    /* 点击取消或空白处立即关闭弹窗并恢复底层画面 */
    ui->confirm_exit_open = 0;
    ui->force_full_paint = 1;
    if (ui->is_streaming && ui->renderer) {
        ce_render_mark_full_dirty(ui->renderer);
    }
    InvalidateRect(ui->hwnd, NULL, FALSE);
}

typedef struct _DOCK_BMI_565 {
    BITMAPINFOHEADER bmiHeader;
    DWORD            bmiColors[3];
} DOCK_BMI_565;

static int ensure_dock_surface(CE_APP_UI *ui, HDC ref_dc, int h) {
    DOCK_BMI_565 bmi;
    void *bits = NULL;
    if (ui->dock_dc && ui->dock_fb && ui->dock_h == h) return 1;
    if (ui->dock_dc) {
        if (ui->dock_old_bmp) SelectObject(ui->dock_dc, ui->dock_old_bmp);
        if (ui->dock_bmp) DeleteObject(ui->dock_bmp);
        DeleteDC(ui->dock_dc);
        ui->dock_dc = NULL; ui->dock_bmp = NULL; ui->dock_old_bmp = NULL; ui->dock_fb = NULL;
    }
    ui->dock_dc = CreateCompatibleDC(ref_dc);
    if (!ui->dock_dc) return 0;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = CP_STREAM_DOCK_W;
    bmi.bmiHeader.biHeight      = -h;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 16;
    bmi.bmiHeader.biCompression = BI_BITFIELDS;
    bmi.bmiColors[0]            = 0xF800;
    bmi.bmiColors[1]            = 0x07E0;
    bmi.bmiColors[2]            = 0x001F;
    ui->dock_bmp = CreateDIBSection(ui->dock_dc, (const BITMAPINFO *)&bmi,
                                    DIB_RGB_COLORS, &bits, NULL, 0);
    if (!ui->dock_bmp || !bits) {
        DeleteDC(ui->dock_dc);
        ui->dock_dc = NULL;
        return 0;
    }
    ui->dock_old_bmp = (HBITMAP)SelectObject(ui->dock_dc, ui->dock_bmp);
    ui->dock_fb = (uint16_t *)bits;
    ui->dock_h = h;
    return 1;
}

static void draw_streaming_sidebar(HDC hdc, int h, CE_APP_UI *ui) {
    RECT rc;
    HFONT old_font;

    if (!ui->sidebar_expanded && ui->sidebar_auto_collapse) {
        SetBkMode(hdc, TRANSPARENT);
        old_font = (HFONT)SelectObject(hdc, ui->font_body);
        fill_round_rect(hdc, 2, h / 2 - 44, 16, h / 2 + 44, 7, ui->br_blue);
        rc.left = 2; rc.top = h / 2 - 44; rc.right = 16; rc.bottom = h / 2 + 44;
        SetTextColor(hdc, RGB(255, 255, 255));
        DrawTextW(hdc, L">", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, old_font);
        return;
    }

    if (ensure_dock_surface(ui, hdc, h)) {
        CE_VEC_CANVAS vc;
        vc.fb = ui->dock_fb;
        vc.stride = CP_STREAM_DOCK_W;
        vc.w = CP_STREAM_DOCK_W;
        vc.h = h;
        draw_carplay_dock_vec(&vc, ui->dock_dc, h, ui, CP_STREAM_DOCK_W);
        BitBlt(hdc, 0, 0, CP_STREAM_DOCK_W, h, ui->dock_dc, 0, 0, SRCCOPY);
    }
}

/* 内存优化: 投屏态设置页与退出弹窗不再分配整屏临时 DIBSection (800x480x2 = 768KB)。
 * 设置页复用主 RGB565 DIB，期间 main.c 视频回调暂停解码，退出时 save_and_exit_settings
 * 清空主缓冲并 mark full dirty；GPU 合成路径已废弃 (r->hw_gpu 恒为 NULL)，
 * 原 present_stream_confirm_gpu 为不可达死路径。 */

/* 投屏态统一上屏: 优先 PowerVR / OpenGL ES 硬件双纹理单次合成，失败自动零感回退 GDI BitBlt */
static void present_streaming_frame(HDC hdc, int w, int h, CE_APP_UI *ui, int dock_dirty) {
    int dock_w = (ui->sidebar_expanded || !ui->sidebar_auto_collapse) ? CP_STREAM_DOCK_W : 0;
    int need_dock = dock_dirty || ui->force_full_paint;

    if (ce_render_has_hw_gpu(ui->renderer)) {
        const uint16_t *dock_ptr = NULL;
        if (dock_w > 0 && ensure_dock_surface(ui, hdc, h)) {
            if (need_dock) {
                CE_VEC_CANVAS vc;
                vc.fb = ui->dock_fb; vc.stride = CP_STREAM_DOCK_W; vc.w = CP_STREAM_DOCK_W; vc.h = h;
                draw_carplay_dock_vec(&vc, ui->dock_dc, h, ui, CP_STREAM_DOCK_W);
            }
            dock_ptr = ui->dock_fb;
        }
        if (ce_render_present_stream_gpu(ui->renderer, dock_ptr, dock_ptr ? CP_STREAM_DOCK_W : 0, h,
                                         need_dock, w, h, ui->force_full_paint) == 0) {
            ui->force_full_paint = 0;
            return;
        }
    }

    ce_render_present_rect(ui->renderer, hdc, dock_w, 0, w - dock_w, h, ui->force_full_paint);
    ui->force_full_paint = 0;
    if (need_dock || dock_w == 0) {
        draw_streaming_sidebar(hdc, h, ui);
    }
}

static void save_and_exit_settings(CE_APP_UI *ui) {
    WCHAR ini_path[260];
    ce_config_get_exe_dir_ini(ini_path, 260);
    if (ce_config_save_to_file(ui->cfg, ini_path) == 0) {
        show_toast(ui, "Config saved to zcarlink.ini");
    } else {
        show_toast(ui, "Config updated in memory");
    }
    ui->in_settings_page = 0;
    ui->force_full_paint = 1;
    if (ui->is_streaming && ui->renderer) {
        /* 设置页复用了主 RGB565 DIB，退出时必须清空，否则静止画面下会残留设置页内容
         * 直到下一帧视频到达 (ce_render_clear 内部已 mark full dirty) */
        ce_render_clear(ui->renderer, vec_rgb(0, 0, 0));
    }
    InvalidateRect(ui->hwnd, NULL, FALSE);
}

static void ui_free_fonts(CE_APP_UI *ui) {
    if (ui->font_title) { DeleteObject(ui->font_title); ui->font_title = NULL; }
    if (ui->font_body)  { DeleteObject(ui->font_body);  ui->font_body = NULL; }
    if (ui->font_small) { DeleteObject(ui->font_small); ui->font_small = NULL; }
    if (ui->font_tiny)  { DeleteObject(ui->font_tiny);  ui->font_tiny = NULL; }
}

static void init_gdi_cache(CE_APP_UI *ui);

static void ui_toggle_language(CE_APP_UI *ui) {
    if (g_lang_zh) {
        g_lang_zh = 0;
        ui->cfg->language = 1;
    } else {
        if (g_cjk_face[0] || ui_find_cjk_font()) {
            g_lang_zh = 1;
            ui->cfg->language = 0;
        } else {
            show_toast(ui, "No Chinese font on this unit - English UI");
            return;
        }
    }
    /* 重新创建字体 (中文需 GB2312 字符集字体) */
    ui_free_fonts(ui);
    {
        HBRUSH keep[11];
        keep[0] = ui->br_bg; keep[1] = ui->br_topbar; keep[2] = ui->br_card; keep[3] = ui->br_card_alt;
        keep[4] = ui->br_blue; keep[5] = ui->br_green; keep[6] = ui->br_amber; keep[7] = ui->br_red;
        keep[8] = ui->br_sidebar; keep[9] = ui->br_white; keep[10] = ui->br_border;
        init_gdi_cache(ui);  /* 会重建画刷，先删除旧画刷避免泄漏 */
        {
            int i;
            for (i = 0; i < 11; i++) if (keep[i]) DeleteObject(keep[i]);
        }
    }
    ui->force_full_paint = 1;
}

static void handle_settings_body_click(CE_APP_UI *ui, int y, int h) {
    int row = -1, i;
    for (i = 0; i < 6; i++) {
        if (y >= SET_ROW_TOP(i) && y <= SET_ROW_TOP(i) + SET_ROW_H) { row = i; break; }
    }
    if (row == 0) {
        if (ui->cfg->max_fps < 30) ui->cfg->max_fps = 30;
        else if (ui->cfg->max_fps < 45) ui->cfg->max_fps = 45;
        else if (ui->cfg->max_fps < 60) ui->cfg->max_fps = 60;
        else ui->cfg->max_fps = 20;
    } else if (row == 1) {
        ui->cfg->enable_audio = !ui->cfg->enable_audio;
    } else if (row == 2) {
        ui->sidebar_auto_collapse = !ui->sidebar_auto_collapse;
        ui->sidebar_expanded = !ui->sidebar_auto_collapse;
    } else if (row == 3) {
        ui->cfg->enable_hw_decode = !ui->cfg->enable_hw_decode;
        if (ui->session && ui->renderer) {
            ui->session->hw_h264_ready = ui->cfg->enable_hw_decode ? ce_render_has_hw_h264(ui->renderer) : 0;
        }
    } else if (row == 4) {
        ui->cfg->fullscreen = !ui->cfg->fullscreen;
    } else if (row == 5) {
        ui_toggle_language(ui);
    } else if (y >= h - Y(62)) {
        save_and_exit_settings(ui);
        return;
    }
    InvalidateRect(ui->hwnd, NULL, FALSE);
}

static void handle_standby_or_settings_click(CE_APP_UI *ui, int x, int y, int w, int h) {
    if (x < CP_DOCK_W) {
        if (y >= h - Y(58)) {
            ui->confirm_exit_open = 1;
            InvalidateRect(ui->hwnd, NULL, FALSE);
            return;
        }
        if (y >= h - Y(120) && y < h - Y(64)) {
            if (ui->in_settings_page) save_and_exit_settings(ui);
            return;
        }
        if (y >= Y(70) && y <= Y(128)) {
            if (ui->in_settings_page) save_and_exit_settings(ui);
            return;
        }
        if (y >= Y(136) && y <= Y(196)) {
            if (ui->in_settings_page) save_and_exit_settings(ui);
            else { ui->in_settings_page = 1; InvalidateRect(ui->hwnd, NULL, FALSE); }
            return;
        }
        if (y >= Y(204) && y <= Y(264)) {
            show_toast(ui, "IP & RAM refreshed");
            InvalidateRect(ui->hwnd, NULL, FALSE);
            return;
        }
        return;
    }

    if (ui->in_settings_page) {
        handle_settings_body_click(ui, y, h);
        return;
    }

    /* 待机主页双卡点击: 左卡刷新连接，右卡进入系统设置 */
    {
        int lx = CP_DOCK_W + 24;
        int rx = w - 24;
        int mx = (lx + rx) / 2;
        if (y >= Y(130) && y <= h - Y(64)) {
            if (x >= mx + 10 && x <= rx) {
                ui->in_settings_page = 1;
                InvalidateRect(ui->hwnd, NULL, FALSE);
            } else if (x >= lx && x <= mx - 10) {
                show_toast(ui, "IP & RAM refreshed");
                InvalidateRect(ui->hwnd, NULL, FALSE);
            }
        }
    }
}

static void map_stream_touch(CE_APP_UI *ui, int x, int y, int w, int h, uint16_t *ox, uint16_t *oy) {
    int dock_w = (ui->sidebar_expanded || !ui->sidebar_auto_collapse) ? CP_STREAM_DOCK_W : 0;
    int vw = (w > dock_w) ? (w - dock_w) : 1;
    int vh = (h > 0) ? h : 1;
    int vid_w = (ui->renderer && ui->renderer->content_w > 0) ? ui->renderer->content_w : ui->cfg->width;
    int vid_h = (ui->renderer && ui->renderer->content_h > 0) ? ui->renderer->content_h : ui->cfg->height;
    int rx = x - dock_w;
    int mx, my;
    if (rx < 0) rx = 0;
    mx = (rx * vid_w) / vw + ui->cfg->touch_offset_x;
    my = (y * vid_h) / vh + ui->cfg->touch_offset_y;
    if (mx < 0) mx = 0;
    if (mx >= vid_w) mx = vid_w - 1;
    if (my < 0) my = 0;
    if (my >= vid_h) my = vid_h - 1;
    *ox = (uint16_t)mx;
    *oy = (uint16_t)my;
}

typedef void (WINAPI *PFN_SystemIdleTimerReset)(void);
static void ui_keep_screen_awake(void) {
    static int s_loaded = 0;
    static PFN_SystemIdleTimerReset s_reset = NULL;
    if (!s_loaded) {
        HMODULE h = LoadLibraryW(L"coredll.dll");
        s_loaded = 1;
        if (h) {
            s_reset = (PFN_SystemIdleTimerReset)GetProcAddressW(h, L"SystemIdleTimerReset");
        }
    }
    if (s_reset) s_reset();
}

static LRESULT CALLBACK ce_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RECT rc;
    int x, y, w, h;

    switch (msg) {
    case WM_ERASEBKGND:
        /* 禁止系统默认背景擦除，彻底杜绝 WinCE 画面闪烁 */
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        GetClientRect(hwnd, &rc);
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
        if (g_ui && g_ui->renderer) {
            if (g_ui->is_streaming && !g_ui->in_settings_page) {
                present_streaming_frame(hdc, w, h, g_ui, 1);
                if (g_ui->confirm_exit_open) {
                    draw_exit_confirm_overlay(hdc, w, h, g_ui);
                }
            } else if (g_ui->renderer->mem_dc) {
                /* 复用 RGB565 DIBSection 做零开销双缓冲绘制待机/设置页（投屏态设置页期间暂停视频解码） */
                EnterCriticalSection(&g_ui->renderer->fb_lock);
                if (g_ui->in_settings_page) {
                    draw_settings_page_buf(g_ui->renderer->mem_dc, g_ui->renderer->fb_rgb565,
                                           g_ui->renderer->width, g_ui->renderer->width, g_ui->renderer->height, g_ui);
                } else {
                    draw_standby_dashboard(g_ui->renderer->mem_dc, g_ui->renderer->width, g_ui->renderer->height, g_ui);
                }
                if (g_ui->confirm_exit_open) {
                    draw_exit_confirm_overlay(g_ui->renderer->mem_dc, g_ui->renderer->width, g_ui->renderer->height, g_ui);
                }
                LeaveCriticalSection(&g_ui->renderer->fb_lock);
                ce_render_present(g_ui->renderer, hdc, w, h, 1);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CE_FRAME_READY:
        /* 高刷直绘通道: 绕过 InvalidateRect->WM_PAINT 二次排队，直接局部 BitBlt 上屏 */
        if (g_ui) {
            InterlockedExchange(&g_ui->frame_pending, 0);
            if (g_ui->is_streaming && g_ui->renderer && !g_ui->in_settings_page && !g_ui->confirm_exit_open) {
                HDC hdc = GetDC(hwnd);
                if (hdc) {
                    GetClientRect(hwnd, &rc);
                    w = rc.right - rc.left;
                    h = rc.bottom - rc.top;
                    present_streaming_frame(hdc, w, h, g_ui, 0);
                    ReleaseDC(hwnd, hdc);
                }
            }
        }
        return 0;

    case WM_CE_STATUS_UPDATE:
        if (g_ui) {
            g_ui->force_full_paint = 1;
            if (g_ui->is_streaming && g_ui->renderer) {
                ce_render_mark_full_dirty(g_ui->renderer);
            }
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_CE_DOCK_UPDATE:
        /* 仅局部刷新左侧停靠栏 (电量/信号变动时 0 闪烁，不干扰右侧投屏视频) */
        if (g_ui && g_ui->is_streaming && !g_ui->in_settings_page && !g_ui->confirm_exit_open &&
            (g_ui->sidebar_expanded || !g_ui->sidebar_auto_collapse)) {
            HDC hdc = GetDC(hwnd);
            if (hdc) {
                GetClientRect(hwnd, &rc);
                if (g_ui->renderer && ce_render_has_hw_gpu(g_ui->renderer)) {
                    present_streaming_frame(hdc, rc.right - rc.left, rc.bottom - rc.top, g_ui, 1);
                } else {
                    draw_streaming_sidebar(hdc, rc.bottom - rc.top, g_ui);
                }
                ReleaseDC(hwnd, hdc);
            }
        }
        return 0;

    case WM_TIMER:
        ui_keep_screen_awake();
        if (g_ui) {
            if (!g_ui->is_streaming) {
                InvalidateRect(hwnd, NULL, FALSE);
            } else if (!g_ui->in_settings_page && !g_ui->confirm_exit_open &&
                       (g_ui->sidebar_expanded || !g_ui->sidebar_auto_collapse)) {
                /* 投屏态每分钟刷新一次左侧停靠栏时钟，避免静止画面时钟停走 */
                static WORD s_last_min = 0xFFFF;
                SYSTEMTIME st;
                GetLocalTime(&st);
                if (st.wMinute != s_last_min) {
                    HDC hdc = GetDC(hwnd);
                    s_last_min = st.wMinute;
                    if (hdc) {
                        GetClientRect(hwnd, &rc);
                        draw_streaming_sidebar(hdc, rc.bottom - rc.top, g_ui);
                        ReleaseDC(hwnd, hdc);
                    }
                }
            }
        }
        return 0;

    case WM_LBUTTONDOWN:
        GetClientRect(hwnd, &rc);
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
        x = (int)(short)LOWORD(lp);
        y = (int)(short)HIWORD(lp);
        if (!g_ui) return 0;

        if (g_ui->confirm_exit_open) {
            handle_exit_confirm_click(g_ui, x, y, w, h);
            return 0;
        }

        if (!g_ui->is_streaming) {
            handle_standby_or_settings_click(g_ui, x, y, w, h);
            return 0;
        }

        /* 投屏态: 折叠拉手展开检测 (非设置页时) */
        if (!g_ui->in_settings_page && !g_ui->sidebar_expanded && g_ui->sidebar_auto_collapse) {
            if (x <= 18 && y >= h / 2 - 50 && y <= h / 2 + 50) {
                g_ui->sidebar_expanded = 1;
                g_ui->force_full_paint = 1;
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
        } else if (x < CP_STREAM_DOCK_W) {
            int auto_hide = 0;
            /* 展开态全圆角左侧 Dock: 导航 / 音乐 / 应用 / 返回 / 设置 / 主页(小房子) / 退出(二次确认) */
            if (y >= Y(56) && y <= Y(110)) {
                if (g_ui->in_settings_page) save_and_exit_settings(g_ui);
                ce_proto_send_key(g_ui->session, CE_KEY_NAV);
                auto_hide = 1;
            } else if (y >= Y(114) && y <= Y(168)) {
                if (g_ui->in_settings_page) save_and_exit_settings(g_ui);
                ce_proto_send_key(g_ui->session, CE_KEY_MUSIC);
                auto_hide = 1;
            } else if (y >= Y(172) && y <= Y(226)) {
                if (g_ui->in_settings_page) save_and_exit_settings(g_ui);
                ce_proto_send_key(g_ui->session, CE_KEY_APPS);
                auto_hide = 1;
            } else if (y >= Y(230) && y <= Y(282)) {
                if (g_ui->in_settings_page) save_and_exit_settings(g_ui);
                else ce_proto_send_key(g_ui->session, CE_KEY_BACK);
                auto_hide = 1;
            } else if (y >= Y(286) && y <= Y(338)) {
                if (g_ui->in_settings_page) {
                    save_and_exit_settings(g_ui);
                } else {
                    g_ui->in_settings_page = 1;
                    g_ui->sidebar_expanded = 1;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            } else if (y >= h - Y(114) && y < h - Y(60)) {
                if (g_ui->in_settings_page) save_and_exit_settings(g_ui);
                ce_proto_send_key(g_ui->session, CE_KEY_HOME);
                auto_hide = 1;
            } else if (y >= h - Y(56)) {
                g_ui->confirm_exit_open = 1;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            if (auto_hide && g_ui->sidebar_auto_collapse && !g_ui->in_settings_page && !g_ui->confirm_exit_open) {
                g_ui->sidebar_expanded = 0;
                g_ui->force_full_paint = 1;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }

        if (g_ui->in_settings_page) {
            handle_settings_body_click(g_ui, y, h);
            return 0;
        }

        {
            uint16_t tx, ty;
            map_stream_touch(g_ui, x, y, w, h, &tx, &ty);
            g_ui->touch_down = 1;
            g_ui->last_touch_x = x;
            g_ui->last_touch_y = y;
            g_ui->last_move_tick = GetTickCount();
            ce_proto_send_touch(g_ui->session, CE_TOUCH_DOWN, tx, ty);
        }
        return 0;

    case WM_MOUSEMOVE:
        if (g_ui && g_ui->is_streaming && g_ui->touch_down && !g_ui->in_settings_page && !g_ui->confirm_exit_open) {
            uint32_t now = GetTickCount();
            x = (int)(short)LOWORD(lp);
            y = (int)(short)HIWORD(lp);
            {
                int dx = x - g_ui->last_touch_x;
                int dy = y - g_ui->last_touch_y;
                if (dx < 0) dx = -dx;
                if (dy < 0) dy = -dy;
                /* 20ms + 4px 死区过滤电阻屏抖动噪点，避免无意义移动包阻塞 USB 发送队列 */
                if ((now - g_ui->last_move_tick >= 20) && (dx + dy >= 4)) {
                    uint16_t tx, ty;
                    GetClientRect(hwnd, &rc);
                    w = rc.right - rc.left;
                    h = rc.bottom - rc.top;
                    g_ui->last_move_tick = now;
                    g_ui->last_touch_x = x;
                    g_ui->last_touch_y = y;
                    map_stream_touch(g_ui, x, y, w, h, &tx, &ty);
                    ce_proto_send_touch(g_ui->session, CE_TOUCH_MOVE, tx, ty);
                }
            }
        }
        return 0;

    case WM_LBUTTONUP:
        if (g_ui && g_ui->touch_down) {
            g_ui->touch_down = 0;
            if (g_ui->is_streaming && !g_ui->in_settings_page && !g_ui->confirm_exit_open) {
                uint16_t tx, ty;
                GetClientRect(hwnd, &rc);
                w = rc.right - rc.left;
                h = rc.bottom - rc.top;
                x = (int)(short)LOWORD(lp);
                y = (int)(short)HIWORD(lp);
                map_stream_touch(g_ui, x, y, w, h, &tx, &ty);
                ce_proto_send_touch(g_ui->session, CE_TOUCH_UP, tx, ty);
            }
        }
        return 0;

    case WM_CLOSE:
        /* 拦截车机原厂桌面/导航守护进程在 10 秒后发来的外部 WM_CLOSE，仅允许用户点“退出”按钮关闭 */
        if (g_ui && !g_ui->exit_requested) {
            ce_boot_log("UI: Ignored external WM_CLOSE");
            return 0;
        }
        break;

    case WM_DESTROY:
        {
            char m[64];
            sprintf(m, "UI: WM_DESTROY (exit_requested=%d)", g_ui ? g_ui->exit_requested : -1);
            ce_boot_log(m);
        }
        if (g_ui) g_ui->exit_requested = 1;
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* 动态解析可选窗口 API (不增加任何静态导入，缺失时自动跳过) */
typedef HWND (WINAPI *PFN_FindWindowW)(LPCWSTR, LPCWSTR);
typedef BOOL (WINAPI *PFN_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
static HWND g_taskbar_hwnd = NULL;

static FARPROC ui_core_proc(const WCHAR *name) {
    HMODULE h = LoadLibraryW(L"coredll.dll");
    FARPROC p = NULL;
    if (h) {
        p = GetProcAddressW(h, name);
        FreeLibrary(h); /* coredll 常驻内存，释放引用计数不影响函数指针 */
    }
    return p;
}

static void ui_enter_fullscreen(HWND hwnd, int w, int h) {
    PFN_FindWindowW  pFind = (PFN_FindWindowW)ui_core_proc(L"FindWindowW");
    PFN_SetWindowPos pPos  = (PFN_SetWindowPos)ui_core_proc(L"SetWindowPos");
    if (pFind) {
        /* 标准 WinCE Explorer 任务栏；车机定制 Shell 通常不存在，找不到即跳过 */
        HWND tb = pFind(L"HHTaskBar", NULL);
        if (tb) {
            ShowWindow(tb, SW_HIDE);
            g_taskbar_hwnd = tb;
            ce_boot_log("UI: HHTaskBar hidden for fullscreen");
        }
    }
    if (pPos) {
        pPos(hwnd, HWND_TOPMOST, 0, 0, w, h, SWP_SHOWWINDOW);
    }
}

static void ui_restore_taskbar(void) {
    if (g_taskbar_hwnd) {
        ShowWindow(g_taskbar_hwnd, SW_SHOW);
        g_taskbar_hwnd = NULL;
    }
}

int ce_ui_create(CE_APP_UI *ui, HINSTANCE hinst, CE_CONFIG *cfg,
                 CE_RENDERER *renderer, CE_PROTO_SESSION *session) {
    WNDCLASSW wc;
    DWORD style;

    if (!ui || !cfg) return -1;
    memset(ui, 0, sizeof(*ui));
    ui->cfg                   = cfg;
    ui->renderer              = renderer;
    ui->session               = session;
    ui->sidebar_auto_collapse = 0;
    ui->sidebar_expanded      = 1;
    ui->force_full_paint      = 1;
    ui->phone_batt_pct        = -1;
    ui->phone_charging        = 0;
    ui->phone_sig_bars        = 0;
    ui->phone_net_type        = 0;
    ui->phone_sig2_bars       = -1;
    strncpy(ui->status_line, "Ready - Waiting for Phone", sizeof(ui->status_line) - 1);

    g_ui_h = cfg->height;
    if (g_ui_h < 240)  g_ui_h = 240;
    if (g_ui_h > 1080) g_ui_h = 1080;
    g_dock_w = ce_calc_standby_dock_w(cfg->width);
    g_stream_dock_w = ce_calc_stream_dock_w(cfg->width);

    /* 默认中文；ROM 无中文字体时自动回退英文 */
    g_lang_zh = 0;
    if (cfg->language == 0) {
        if (ui_find_cjk_font()) {
            g_lang_zh = 1;
        } else {
            ce_boot_log("UI: no Chinese font, fallback to English (put zcarlink_font.ttf next to exe)");
        }
    }

    init_gdi_cache(ui);
    g_ui = ui;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = ce_wnd_proc;
    wc.hInstance     = hinst;
    wc.lpszClassName = L"ZCarlinkWndClass";
    wc.hbrBackground = NULL; /* 禁用系统背景刷，配合 WM_ERASEBKGND 零闪烁 */
    if (!RegisterClassW(&wc)) {
        ce_boot_log("UI: RegisterClassW failed (class may already exist)");
    }

    {
        WCHAR wnd_title[48];
        swprintf(wnd_title, L"ZCarlink+ v%hs", ZCARLINK_VERSION_STR);
        /* WinCE 不支持 WS_OVERLAPPEDWINDOW 中的 THICKFRAME/MIN/MAXBOX，窗口模式只用 CAPTION|SYSMENU */
        style = cfg->fullscreen ? (WS_POPUP | WS_VISIBLE) : (WS_CAPTION | WS_SYSMENU | WS_VISIBLE);
        ui->hwnd = CreateWindowW(L"ZCarlinkWndClass", wnd_title, style,
                                 0, 0, cfg->width, cfg->height,
                                 NULL, NULL, hinst, NULL);
        if (!ui->hwnd && cfg->fullscreen == 0) {
            ce_boot_log("UI: windowed CreateWindow failed, retry WS_POPUP");
            ui->hwnd = CreateWindowW(L"ZCarlinkWndClass", wnd_title, WS_POPUP | WS_VISIBLE,
                                     0, 0, cfg->width, cfg->height, NULL, NULL, hinst, NULL);
        }
    }
    if (!ui->hwnd) {
        char m[64];
        sprintf(m, "UI: CreateWindow failed, err=%lu", (unsigned long)GetLastError());
        ce_boot_log(m);
        ce_ui_destroy(ui);
        return -1;
    }

    if (cfg->fullscreen) {
        ui_enter_fullscreen(ui->hwnd, cfg->width, cfg->height);
    }
    ShowWindow(ui->hwnd, SW_SHOW);
    UpdateWindow(ui->hwnd);
    SetTimer(ui->hwnd, 1, 2000, NULL);
    return 0;
}

void ce_ui_post_frame(CE_APP_UI *ui) {
    if (ui && ui->hwnd) {
        /* 合并积压通知，防止高刷时消息队列堆积 */
        if (InterlockedExchange(&ui->frame_pending, 1) == 0) {
            PostMessageW(ui->hwnd, WM_CE_FRAME_READY, 0, 0);
        }
    }
}

void ce_ui_post_status(CE_APP_UI *ui, const char *text, int streaming) {
    int was_streaming;
    if (!ui) return;
    was_streaming = ui->is_streaming;
    if (text) {
        strncpy(ui->status_line, text, sizeof(ui->status_line) - 1);
        ui->status_line[sizeof(ui->status_line) - 1] = '\0';
    }
    /* 待机切投屏瞬间立即清空帧缓冲，彻底杜绝旧待机左侧栏右移 64px 形成双侧栏残影 */
    if (streaming && !was_streaming && ui->renderer) {
        ui->in_settings_page = 0;
        ui->confirm_exit_open = 0;
        ui->touch_down = 0;
        ce_render_clear(ui->renderer, vec_rgb(0, 0, 0));
    } else if (!streaming) {
        ui->touch_down      = 0;
        ui->phone_batt_pct  = -1;
        ui->phone_charging  = 0;
        ui->phone_sig_bars  = 0;
        ui->phone_net_type  = 0;
        ui->phone_sig2_bars = -1;
    }
    ui->is_streaming = streaming;
    if (ui->hwnd) {
        PostMessageW(ui->hwnd, WM_CE_STATUS_UPDATE, 0, 0);
    }
}

void ce_ui_post_phone_status(CE_APP_UI *ui, int batt_pct, int charging, int sig_bars, int net_type, int sig2_bars) {
    int changed = 0;
    if (!ui) return;
    if (batt_pct < -1) batt_pct = -1;
    if (batt_pct > 100) batt_pct = 100;
    charging = charging ? 1 : 0;
    if (sig_bars < 0) sig_bars = 0;
    if (sig_bars > 4) sig_bars = 4;
    if (net_type < 0 || net_type > 3) net_type = 0;
    if (sig2_bars < -1) sig2_bars = -1;
    if (sig2_bars > 4) sig2_bars = 4;

    if (ui->phone_batt_pct != batt_pct || ui->phone_charging != charging ||
        ui->phone_sig_bars != sig_bars || ui->phone_net_type != net_type ||
        ui->phone_sig2_bars != sig2_bars) {
        ui->phone_batt_pct  = batt_pct;
        ui->phone_charging  = charging;
        ui->phone_sig_bars  = sig_bars;
        ui->phone_net_type  = net_type;
        ui->phone_sig2_bars = sig2_bars;
        changed = 1;
    }
    if (changed && ui->hwnd) {
        PostMessageW(ui->hwnd, WM_CE_DOCK_UPDATE, 0, 0);
    }
}

void ce_ui_run_loop(CE_APP_UI *ui) {
    MSG msg;
    while (!ui->exit_requested) {
        BOOL r = GetMessageW(&msg, NULL, 0, 0);
        if (r < 0) {
            ce_boot_log("UI: GetMessageW error, exit loop");
            break;
        }
        if (r == 0) {
            if (ui->exit_requested) break;
            ce_boot_log("UI: Ignored external WM_QUIT");
            Sleep(50);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}
