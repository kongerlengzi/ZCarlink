#ifndef UI_MAIN_H
#define UI_MAIN_H

#include "ce_platform.h"
#include "config.h"
#include "media_render.h"
#include "protocol.h"

#define WM_CE_FRAME_READY   (WM_APP + 1)
#define WM_CE_STATUS_UPDATE (WM_APP + 2)
#define WM_CE_DOCK_UPDATE   (WM_APP + 3)

/* 车机端版本号单一来源 (UI 关于页 / 启动日志 / 自检工具共用)，作者: EVOLZ */
#define ZCARLINK_VERSION_STR "2.19.2"
#define ZCARLINK_AUTHOR_STR  "EVOLZ"

typedef struct _CE_APP_UI {
    HWND              hwnd;
    CE_CONFIG        *cfg;
    CE_RENDERER      *renderer;
    CE_PROTO_SESSION *session;
    volatile int      is_streaming;
    volatile int      exit_requested;
    volatile LONG     frame_pending;
    volatile int      in_settings_page;
    int               confirm_exit_open;
    int               sidebar_expanded;
    int               sidebar_auto_collapse;
    int               force_full_paint;
    char              status_line[128];
    char              ip_addr_str[96];
    char              toast_line[96];
    uint32_t          toast_until_tick;
    int               touch_down;
    int               last_touch_x;
    int               last_touch_y;
    uint32_t          last_move_tick;
    uint32_t          last_fps_tick;
    uint32_t          last_frame_count;
    uint32_t          last_byte_count;
    uint32_t          cur_fps;
    uint32_t          cur_kbps;

    /* 手机端实时状态 (通过心跳遥测同步，绘制于侧边栏左上角状态区，支持单/双卡信号) */
    volatile int      phone_batt_pct;   /* -1 = 未知, 0..100 */
    volatile int      phone_charging;   /* 1 = 充电中, 0 = 未充电 */
    volatile int      phone_sig_bars;   /* 0..4 格 SIM1/主信号 */
    volatile int      phone_net_type;   /* 0=无, 1=4G, 2=5G, 3=WiFi */
    volatile int      phone_sig2_bars;  /* -1 = 单卡, 0..4 格 SIM2 副卡信号 */

    /* 启动时一次性缓存的 GDI 资源 (零 WM_PAINT 句柄抖动) */
    HBRUSH            br_bg;
    HBRUSH            br_topbar;
    HBRUSH            br_card;
    HBRUSH            br_card_alt;
    HBRUSH            br_blue;
    HBRUSH            br_green;
    HBRUSH            br_amber;
    HBRUSH            br_red;
    HBRUSH            br_sidebar;
    HBRUSH            br_white;
    HBRUSH            br_border;
    HFONT             font_title;
    HFONT             font_body;
    HFONT             font_small;
    HFONT             font_tiny;

    /* 投屏态 64x480 抗锯齿矢量侧边栏离屏缓存 (零毛边、单次 BitBlt 零闪烁) */
    HDC               dock_dc;
    HBITMAP           dock_bmp;
    HBITMAP           dock_old_bmp;
    uint16_t         *dock_fb;
    int               dock_h;
} CE_APP_UI;

int  ce_ui_create(CE_APP_UI *ui, HINSTANCE hinst, CE_CONFIG *cfg,
                  CE_RENDERER *renderer, CE_PROTO_SESSION *session);
void ce_ui_destroy(CE_APP_UI *ui);
void ce_ui_post_frame(CE_APP_UI *ui);
void ce_ui_post_status(CE_APP_UI *ui, const char *text, int streaming);
void ce_ui_post_phone_status(CE_APP_UI *ui, int batt_pct, int charging, int sig_bars, int net_type, int sig2_bars);
void ce_ui_run_loop(CE_APP_UI *ui);

#endif /* UI_MAIN_H */
