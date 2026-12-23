#include "ce_platform.h"
#include "ce_ws2_dyn.h"
#include "config.h"
#include "mem_pool.h"
#include "transport.h"
#include "protocol.h"
#include "carlife_proto.h"
#include "media_render.h"
#include "audio_out.h"
#include "ui_main.h"
#include "adb_usb.h"

/*
 * ZCarlink WinCE 6.0 主程序入口
 * 内存策略:
 *   - 单实例运行 (防重复启动耗尽 <128MB 物理内存)
 *   - 一次性分配静态缓冲池与 16-bit RGB565 DIBSection (~2MB 总内存占用)
 *   - 并行监听 Wi-Fi / USB / 经典蓝牙 SPP / CarLife(CarWith) 四大通道
 */

typedef struct _APP_STATE {
    CE_CONFIG        cfg;
    CE_FRAME_POOL    pool;
    CE_RENDERER      renderer;
    CE_AUDIO_OUT     audio;
    CE_PROTO_SESSION session;
    CE_APP_UI        ui;
#ifndef ZCARLINK_NO_WIFI
    CE_TRANSPORT     t_wifi;
    CE_TRANSPORT     t_bt;
#endif
    CE_TRANSPORT     t_usb;
    volatile int     stop_flag;
} APP_STATE;

static APP_STATE g_app;

#if defined(__GNUC__)
/*
 * 关键兼容性修复 (SiRF Atlas V / 精简版 WinCE 6.0 ARM ROM):
 * CeGCC 0.59.1 的 crt3.o 启动入口 WinMainCRTStartup 会默认静态导入 COREDLL._fpreset，
 * 但很多精简版 WinCE 6.0 ARM 内核并未导出 _fpreset，导致程序双击毫无反应或报缺少组件。
 * 在本程序内提供空实现直接覆盖，彻底消除 COREDLL._fpreset 静态导入依赖。
 */
void _fpreset(void) { }
#endif

static void on_proto_status(void *ud, CE_PROTO_ID proto, const char *text, int connected) {
    APP_STATE *app = (APP_STATE *)ud;
    (void)proto;
    ce_ui_post_status(&app->ui, text, connected);
}

static void on_proto_tile_rle(void *ud, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              const uint8_t *rle_data, uint32_t rle_len) {
    APP_STATE *app = (APP_STATE *)ud;
    /* 设置页复用主 DIB 显示，期间跳过视频解码，避免覆盖设置页且省内存带宽 */
    if (app->ui.in_settings_page) return;
    ce_render_decode_tile_rle(&app->renderer, x, y, w, h, rle_data, rle_len);
}

static void on_proto_raw565(void *ud, uint16_t w, uint16_t h,
                            const uint8_t *pixels, uint32_t len) {
    APP_STATE *app = (APP_STATE *)ud;
    if (app->ui.in_settings_page) return;
    ce_render_blit_raw565(&app->renderer, w, h, pixels, len);
}

static void on_proto_encoded(void *ud, uint8_t codec_type, const uint8_t *data, uint32_t len) {
    APP_STATE *app = (APP_STATE *)ud;
    if (app->ui.in_settings_page) return;
    if (ce_render_decode_encoded(&app->renderer, codec_type, data, len) == 0) {
        ce_ui_post_frame(&app->ui);
    }
}

static void on_proto_audio_pcm(void *ud, const uint8_t *pcm, uint32_t len,
                               uint32_t sample_rate, uint16_t ch) {
    APP_STATE *app = (APP_STATE *)ud;
    CE_MEM_INFO mi;
    if (!app->cfg.enable_audio) return;
    /* 极低内存安全保护: 可用物理内存 < 3MB 时优先保视频渲染不 OOM */
    ce_get_mem_info(&mi);
    if (mi.avail_phys_kb < 3072) return;
    /* 按需延迟打开声卡，仅在真实收到 PCM 音频流时才占用 waveOut，平时完全让给原车蓝牙 A2DP */
    if (!app->audio.is_open) {
        if (ce_audio_init(&app->audio, sample_rate ? sample_rate : app->cfg.sample_rate,
                          ch ? ch : app->cfg.channels,
                          app->cfg.bits_per_sample, app->cfg.audio_buffers) != 0) {
            return;
        }
    }
    ce_audio_write_pcm(&app->audio, pcm, len);
}

static void on_proto_frame_commit(void *ud) {
    APP_STATE *app = (APP_STATE *)ud;
    ce_ui_post_frame(&app->ui);
}

static void on_proto_phone_status(void *ud, int batt_pct, int charging, int sig_bars, int net_type, int sig2_bars) {
    APP_STATE *app = (APP_STATE *)ud;
    ce_ui_post_phone_status(&app->ui, batt_pct, charging, sig_bars, net_type, sig2_bars);
}

/* 通用单传输通道监听线程 */
static DWORD WINAPI transport_worker_thread(LPVOID param) {
    CE_TRANSPORT *t = (CE_TRANSPORT *)param;
    if (!t || !t->ops) return 0;

    /* 提升传输与解码线程至 ABOVE_NORMAL，充分释放 WinCE 用户态 ARM11 性能 (内核蓝牙驱动优先级更高不受影响) */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    if (t->ops->open(t, &g_app.cfg) != 0) {
        return 0; /* 当前车机可能无此硬件通道 (如无微软蓝牙栈或无 USB 串口) */
    }

    while (!g_app.stop_flag) {
        int r = t->ops->accept_or_connect(t, 500);
        if (r == 1) {
            ce_proto_run_session(&g_app.session, t);
            t->ops->disconnect_client(t);
        } else if (r < 0) {
            Sleep(1000);
        }
    }

    t->ops->close(t);
    return 0;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPTSTR lpCmdLine, int nCmdShow) {
    HANDLE h_mutex;
    WCHAR ini_path[260];
    CE_PROTO_CALLBACKS cbs;
    HANDLE h_thr_usb = NULL;
#ifndef ZCARLINK_NO_WIFI
    HANDLE h_thr_wifi = NULL;
    HANDLE h_thr_bt = NULL;
#endif
    int workers_clean = 1;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

#ifdef ZCARLINK_NO_WIFI
    ce_boot_log("=== ZCarlink WinCE6 Boot (USB-Only Edition) ===");
#else
    ce_boot_log("=== ZCarlink WinCE6 Boot (Wi-Fi + USB Full Edition) ===");
#endif

    /* 单实例保护 (若检测到旧版本或卡死实例正在运行，自动结束旧实例并无缝启动新版本，无需重启车机!) */
    h_mutex = CreateMutexW(NULL, TRUE, L"ZCarlink_SingleInstance_Mutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        typedef HWND   (WINAPI *PFN_FindWindowW)(LPCWSTR, LPCWSTR);
        typedef int    (WINAPI *PFN_GetWindowTextW)(HWND, LPWSTR, int);
        typedef DWORD  (WINAPI *PFN_GetWindowThreadProcessId)(HWND, LPDWORD);
        typedef HANDLE (WINAPI *PFN_OpenProcess)(DWORD, BOOL, DWORD);
        typedef BOOL   (WINAPI *PFN_SetForegroundWindow)(HWND);
        HMODULE hcore = LoadLibraryW(L"coredll.dll");
        int replaced = 0;
        if (hcore) {
            PFN_FindWindowW pFind = (PFN_FindWindowW)GetProcAddressW(hcore, L"FindWindowW");
            PFN_GetWindowTextW pText = (PFN_GetWindowTextW)GetProcAddressW(hcore, L"GetWindowTextW");
            PFN_GetWindowThreadProcessId pPid = (PFN_GetWindowThreadProcessId)GetProcAddressW(hcore, L"GetWindowThreadProcessId");
            PFN_OpenProcess pOpen = (PFN_OpenProcess)GetProcAddressW(hcore, L"OpenProcess");
            PFN_SetForegroundWindow pFg = (PFN_SetForegroundWindow)GetProcAddressW(hcore, L"SetForegroundWindow");
            HWND old_wnd = pFind ? pFind(L"ZCarlinkWndClass", NULL) : NULL;
            if (old_wnd) {
                WCHAR cur_title[64], want_title[64];
                cur_title[0] = 0;
                if (pText) pText(old_wnd, cur_title, 64);
                swprintf(want_title, L"ZCarlink+ v%hs", ZCARLINK_VERSION_STR);
                if (wcscmp(cur_title, want_title) != 0 && pPid && pOpen) {
                    DWORD pid = 0;
                    pPid(old_wnd, &pid);
                    if (pid != 0) {
                        HANDLE hp = pOpen(0x0001 /* PROCESS_TERMINATE */, FALSE, pid);
                        if (hp) {
                            ce_boot_log("Upgrading: terminating older running ZCarlink instance...");
                            TerminateProcess(hp, 0);
                            CloseHandle(hp);
                            Sleep(450);
                            if (h_mutex) CloseHandle(h_mutex);
                            h_mutex = CreateMutexW(NULL, TRUE, L"ZCarlink_SingleInstance_Mutex");
                            replaced = 1;
                        }
                    }
                } else if (pFg) {
                    pFg(old_wnd);
                }
            }
            FreeLibrary(hcore);
        }
        if (!replaced) {
            ce_boot_log("Already running, exit");
            if (h_mutex) CloseHandle(h_mutex);
            return 0;
        }
    }

    memset(&g_app, 0, sizeof(g_app));

    /* 1. 加载同目录 zcarlink.ini 配置 */
    ce_config_get_exe_dir_ini(ini_path, 260);
    if (ce_config_load_from_file(&g_app.cfg, ini_path) != 0) {
        ce_boot_log("Config: zcarlink.ini not found/readable, using defaults");
        ce_config_set_defaults(&g_app.cfg);
    }
    {
        char m[160];
        CE_MEM_INFO mi;
        ce_get_mem_info(&mi);
        sprintf(m, "Ver %s (Author %s) | Screen %dx%d | Cfg %dx%d@%dfps | RAM free %lu/%lu KB | Usb=%s",
                ZCARLINK_VERSION_STR, ZCARLINK_AUTHOR_STR,
                GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                g_app.cfg.width, g_app.cfg.height, g_app.cfg.max_fps,
                (unsigned long)mi.avail_phys_kb, (unsigned long)mi.total_phys_kb,
                g_app.cfg.usb_device);
        ce_boot_log(m);
    }

#ifndef ZCARLINK_NO_WIFI
    /* 2. 动态加载 Winsock2 (仅保留 Wi-Fi 版本启用；即使车机无 ws2.dll 也绝不影响启动) */
    ce_ws2_init();
#endif

    /* 3. 初始化静态内存池 (失败时自动降级到 256KB 再试一次) */
    if (ce_frame_pool_init(&g_app.pool, (uint32_t)g_app.cfg.video_buffer_kb) != 0) {
        ce_boot_log("Frame pool alloc failed, retry with 256KB");
        g_app.cfg.video_buffer_kb = 256;
        if (ce_frame_pool_init(&g_app.pool, 256) != 0) {
            ce_boot_log("Frame pool alloc failed again");
            MessageBoxW(NULL, L"Out of Memory allocating video pool!", L"ZCarlink", MB_OK);
#ifndef ZCARLINK_NO_WIFI
            ce_ws2_shutdown();
#endif
            if (h_mutex) CloseHandle(h_mutex);
            return -1;
        }
    }
    ce_boot_log("Frame pool OK");

    /* 4. 音频输出改为按需延迟打开 (默认不调用 waveOutOpen，避免干扰原车蓝牙 A2DP 音乐断连) */

    /* 5. 初始化协议管理器 */
    memset(&cbs, 0, sizeof(cbs));
    cbs.user_data           = &g_app;
    cbs.on_status_change    = on_proto_status;
    cbs.on_video_tile_rle   = on_proto_tile_rle;
    cbs.on_video_raw_rgb565 = on_proto_raw565;
    cbs.on_video_encoded    = on_proto_encoded;
    cbs.on_audio_pcm        = on_proto_audio_pcm;
    cbs.on_frame_commit     = on_proto_frame_commit;
    cbs.on_phone_status     = on_proto_phone_status;
    ce_proto_session_init(&g_app.session, &g_app.cfg, &g_app.pool, &cbs);

    /* 6. 创建主窗口与 RGB565 渲染器 */
    if (ce_ui_create(&g_app.ui, hInstance, &g_app.cfg, &g_app.renderer, &g_app.session) != 0) {
        ce_boot_log("UI create failed");
        ce_frame_pool_destroy(&g_app.pool);
#ifndef ZCARLINK_NO_WIFI
        ce_ws2_shutdown();
#endif
        if (h_mutex) CloseHandle(h_mutex);
        return -1;
    }
    ce_render_init_ex(&g_app.renderer, g_app.ui.hwnd, g_app.cfg.width, g_app.cfg.height,
                      g_app.cfg.enable_hw_decode);
    g_app.session.hw_h264_ready = ce_render_has_hw_h264(&g_app.renderer);
    InvalidateRect(g_app.ui.hwnd, NULL, FALSE);
    ce_boot_log("UI & Renderer OK");

    /* 7. 启动各传输通道与协议服务 */
    ce_transport_usb_init(&g_app.t_usb);
#ifndef ZCARLINK_NO_WIFI
    ce_transport_wifi_init(&g_app.t_wifi);
    ce_transport_bt_init(&g_app.t_bt);

    if (ce_ws2_is_ready()) {
        ce_wifi_start_discovery_beacon(&g_app.cfg, &g_app.stop_flag);
        carlife_start_server_threads(&g_app.session);
        h_thr_wifi = CreateThread(NULL, 32768, transport_worker_thread, &g_app.t_wifi, 0, NULL);
        h_thr_bt   = CreateThread(NULL, 32768, transport_worker_thread, &g_app.t_bt, 0, NULL);
    }
#endif

    h_thr_usb = CreateThread(NULL, 16384, transport_worker_thread, &g_app.t_usb, 0, NULL);
    ce_boot_log(h_thr_usb ? "USB worker started" : "USB worker thread create FAILED");

    /* 8. 运行 Win32 主消息循环 */
    ce_ui_run_loop(&g_app.ui);

    /* 9. 优雅清理释放所有资源 (先等待后台传输线程安全退出，彻底杜绝退出瞬间释放缓冲导致访存崩溃) */
    g_app.stop_flag = 1;
    ce_proto_stop(&g_app.session);
#ifndef ZCARLINK_NO_WIFI
    carlife_stop_server_threads();
#endif
    if (h_thr_usb) {
        if (WaitForSingleObject(h_thr_usb, 1500) != WAIT_OBJECT_0) workers_clean = 0;
        CloseHandle(h_thr_usb);
    }
#ifndef ZCARLINK_NO_WIFI
    if (h_thr_wifi) {
        if (WaitForSingleObject(h_thr_wifi, 800) != WAIT_OBJECT_0) workers_clean = 0;
        CloseHandle(h_thr_wifi);
    }
    if (h_thr_bt) {
        if (WaitForSingleObject(h_thr_bt, 800) != WAIT_OBJECT_0) workers_clean = 0;
        CloseHandle(h_thr_bt);
    }
#endif
    adb_unregister_vendor_keys();

    ce_ui_destroy(&g_app.ui);
    ce_audio_destroy(&g_app.audio);
    if (workers_clean) {
        ce_render_destroy(&g_app.renderer);
        ce_proto_session_destroy(&g_app.session);
        ce_frame_pool_destroy(&g_app.pool);
    }
#ifndef ZCARLINK_NO_WIFI
    if (workers_clean) ce_ws2_shutdown();
#endif
    if (h_mutex) CloseHandle(h_mutex);
    ce_boot_log("=== ZCarlink Exit Clean ===");
    return 0;
}
