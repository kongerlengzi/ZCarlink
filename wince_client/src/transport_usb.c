#include "transport.h"
#include "adb_usb.h"
#include "ce_ws2_dyn.h"

/*
 * WinCE 6.0 USB 传输层 (USB ADB 端口转发为主通道):
 *   1. 启动时自动注册同目录 / \Windows\ 下的 adb_driver.dll
 *   2. 自动探测 ADB1:/ADB2: (ADB 协议) 与 AOA1: (原始字节流)
 *      ※ 绝不自动探测 COM1:/COM2:/USB1: —— SiRF 车机的 COM 口通常接 GPS/蓝牙模块，
 *        误打开并改波特率会导致导航失去定位。只有在 zcarlink.ini 显式配置时才使用。
 *   3. ADB 发送走独立异步发送线程:
 *      adb_driver.dll 的 ADB_Read/ADB_Write 共用同一把内部临界区且每次最长等待 1000ms，
 *      若在 UI 线程直接 WriteFile，触控会卡住整个界面。改为入队 + 后台线程发送，UI 零阻塞。
 */

#define USB_TXQ_SIZE 16384U

typedef struct _USB_PRIV {
    HANDLE      h_dev;
    int         is_comm_dev;
    int         is_adb_dev;
    uint16_t    adb_tcp_port;
    char        cfg_dev_name[32];
    char        active_dev_name[32];
    uint32_t    baud_rate;
    uint32_t    last_probe_tick;
    uint32_t    last_fail_log_tick;
    ADB_USB_CTX adb;

    /* ADB 异步发送队列 + 免 Root ADB Shell 命令队列 */
    CRITICAL_SECTION q_lock;
    HANDLE           q_event;
    HANDLE           q_thread;
    volatile int     q_stop;
    uint8_t          q_buf[USB_TXQ_SIZE];
    uint32_t         q_head;
    uint32_t         q_len;
    uint32_t         q_dropped;

    char             sh_q[8][524];
    int              sh_head;
    int              sh_count;
} USB_PRIV;

static USB_PRIV g_usb_priv;

static int is_adb_device_name(const char *name) {
    if (!name) return 0;
    return (strncmp(name, "ADB", 3) == 0 || strncmp(name, "adb", 3) == 0);
}

static int is_comm_device_name(const char *name) {
    if (!name) return 0;
    return (strncmp(name, "COM", 3) == 0 || strncmp(name, "com", 3) == 0);
}

/* ---------------- 异步发送队列 ---------------- */
static void txq_reset(USB_PRIV *p) {
    EnterCriticalSection(&p->q_lock);
    p->q_head   = 0;
    p->q_len    = 0;
    p->sh_head  = 0;
    p->sh_count = 0;
    LeaveCriticalSection(&p->q_lock);
}

int ce_usb_exec_adb_shell(const char *cmd) {
    USB_PRIV *p = &g_usb_priv;
    int slot;
    if (!cmd || !cmd[0] || !p->is_adb_dev || !p->adb.cnxn_ready) return -1;
    EnterCriticalSection(&p->q_lock);
    if (p->sh_count < 8) {
        slot = (p->sh_head + p->sh_count) & 7;
        strncpy(p->sh_q[slot], cmd, 520);
        p->sh_q[slot][520] = '\0';
        p->sh_count++;
    }
    LeaveCriticalSection(&p->q_lock);
    if (p->q_event) SetEvent(p->q_event);
    return 0;
}

static int shq_pop(USB_PRIV *p, char *out, size_t cap) {
    int ok = 0;
    EnterCriticalSection(&p->q_lock);
    if (p->sh_count > 0) {
        strncpy(out, p->sh_q[p->sh_head], cap - 1);
        out[cap - 1] = '\0';
        p->sh_head = (p->sh_head + 1) & 7;
        p->sh_count--;
        ok = 1;
    }
    LeaveCriticalSection(&p->q_lock);
    return ok;
}

/* 整包原子入队；空间不足时丢弃整包 (触控/心跳可丢，绝不阻塞 UI) */
static int txq_push(USB_PRIV *p, const uint8_t *buf, uint32_t len) {
    uint32_t tail, first;
    if (len == 0) return 0;
    EnterCriticalSection(&p->q_lock);
    if (len > USB_TXQ_SIZE - p->q_len) {
        p->q_dropped++;
        LeaveCriticalSection(&p->q_lock);
        return (int)len;
    }
    tail  = (p->q_head + p->q_len) % USB_TXQ_SIZE;
    first = USB_TXQ_SIZE - tail;
    if (first > len) first = len;
    memcpy(p->q_buf + tail, buf, first);
    if (len > first) memcpy(p->q_buf, buf + first, len - first);
    p->q_len += len;
    LeaveCriticalSection(&p->q_lock);
    if (p->q_event) SetEvent(p->q_event);
    return (int)len;
}

static uint32_t txq_pop(USB_PRIV *p, uint8_t *out, uint32_t max_len) {
    uint32_t n, first;
    EnterCriticalSection(&p->q_lock);
    n = (p->q_len < max_len) ? p->q_len : max_len;
    first = USB_TXQ_SIZE - p->q_head;
    if (first > n) first = n;
    memcpy(out, p->q_buf + p->q_head, first);
    if (n > first) memcpy(out + first, p->q_buf, n - first);
    p->q_head = (p->q_head + n) % USB_TXQ_SIZE;
    p->q_len -= n;
    LeaveCriticalSection(&p->q_lock);
    return n;
}

static DWORD WINAPI usb_adb_tx_thread(LPVOID param) {
    USB_PRIV *p = (USB_PRIV *)param;
    static uint8_t chunk[4000];
    static char sh_cmd[524];
    while (!p->q_stop) {
        uint32_t n;
        WaitForSingleObject(p->q_event, 200);
        while (!p->q_stop && p->is_adb_dev && p->adb.cnxn_ready) {
            int did_work = 0;
            if (shq_pop(p, sh_cmd, sizeof(sh_cmd))) {
                adb_usb_shell_exec(&p->adb, sh_cmd);
                did_work = 1;
            }
            if (p->adb.stream_open) {
                n = txq_pop(p, chunk, sizeof(chunk));
                if (n > 0) {
                    did_work = 1;
                    if (adb_usb_stream_send(&p->adb, chunk, n) < 0) {
                        ce_boot_log("USB-ADB: tx failed, stream closed");
                        break;
                    }
                }
            }
            if (!did_work) break;
        }
    }
    return 0;
}

/* ---------------- 设备探测 ---------------- */
static int try_open_device(USB_PRIV *p, const char *dev_name) {
    WCHAR wdev[32];
    DCB dcb;
    COMMTIMEOUTS cto;
    HANDLE h;
    int i;

    if (!dev_name || dev_name[0] == '\0') return -1;
    for (i = 0; i < 31 && dev_name[i]; i++) {
        wdev[i] = (WCHAR)(uint8_t)dev_name[i];
    }
    wdev[i] = L'\0';

    h = CreateFileW(wdev, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        static DWORD s_last_adb1_err = 0xFFFFFFFFU;
        if (strcmp(dev_name, "ADB1:") == 0) {
            DWORD err = GetLastError();
            if (err != s_last_adb1_err) {
                char m[80];
                s_last_adb1_err = err;
                sprintf(m, "USB: CreateFile(ADB1:) failed err=%lu", (unsigned long)err);
                ce_boot_log(m);
            }
        }
        return -1;
    }

    p->h_dev       = h;
    p->is_comm_dev = 0;
    p->is_adb_dev  = is_adb_device_name(dev_name);

    /* 仅对用户显式配置的 COMx: 设置串口参数 */
    if (!p->is_adb_dev && is_comm_device_name(dev_name)) {
        memset(&dcb, 0, sizeof(dcb));
        dcb.DCBlength = sizeof(dcb);
        if (GetCommState(h, &dcb)) {
            p->is_comm_dev = 1;
            dcb.BaudRate = p->baud_rate;
            dcb.ByteSize = 8;
            dcb.Parity   = NOPARITY;
            dcb.StopBits = ONESTOPBIT;
            dcb.fBinary  = TRUE;
            SetCommState(h, &dcb);

            memset(&cto, 0, sizeof(cto));
            cto.ReadIntervalTimeout         = 20;
            cto.ReadTotalTimeoutConstant    = 200;
            cto.ReadTotalTimeoutMultiplier  = 1;
            cto.WriteTotalTimeoutConstant   = 500;
            cto.WriteTotalTimeoutMultiplier = 1;
            SetCommTimeouts(h, &cto);
            PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
        }
    }

    strncpy(p->active_dev_name, dev_name, sizeof(p->active_dev_name) - 1);
    p->active_dev_name[sizeof(p->active_dev_name) - 1] = '\0';
    {
        char m[64];
        sprintf(m, "USB: Opened %s (%s)", dev_name, p->is_adb_dev ? "ADB" : (p->is_comm_dev ? "COM" : "RAW"));
        ce_boot_log(m);
    }
    return 0;
}

static int probe_usb_devices(CE_TRANSPORT *t) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    char ours[8];
    int i;

    /* 1. 先查 Drivers\Active: 百度 adb_driver 接管手机后才会出现属于它的 ADBn: */
    adb_refresh_active_devices();
    if (adb_find_our_device(ours, sizeof(ours)) && try_open_device(p, ours) == 0) {
        t->state = CE_LINK_LISTENING;
        sprintf(t->peer_info, "USB %s", p->active_dev_name);
        return 0;
    }

    /* 2. 用户显式配置的设备 (若确认属于其它软件的驱动则跳过) */
    if (p->cfg_dev_name[0] && !adb_device_is_foreign(p->cfg_dev_name) &&
        try_open_device(p, p->cfg_dev_name) == 0) {
        t->state = CE_LINK_LISTENING;
        sprintf(t->peer_info, "USB %s", p->active_dev_name);
        return 0;
    }

    /* 3. 其余 ADB/AOA 设备，跳过属于其它驱动的 (绝不自动打开 COM 口) */
    {
        static const char *auto_devs[] = { "ADB1:", "ADB2:", "ADB3:", "ADB4:", "ADB5:", "AOA1:" };
        for (i = 0; i < (int)(sizeof(auto_devs) / sizeof(auto_devs[0])); i++) {
            if (strcmp(auto_devs[i], p->cfg_dev_name) == 0) continue;
            if (adb_device_is_foreign(auto_devs[i])) continue;
            if (try_open_device(p, auto_devs[i]) == 0) {
                t->state = CE_LINK_LISTENING;
                sprintf(t->peer_info, "USB %s", p->active_dev_name);
                return 0;
            }
        }
    }
    return -1;
}

static int usb_open(CE_TRANSPORT *t, const CE_CONFIG *cfg) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    memset(p, 0, sizeof(*p));
    p->h_dev = INVALID_HANDLE_VALUE;
    adb_ctx_init(&p->adb);
    InitializeCriticalSection(&p->q_lock);
    p->q_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* 默认将 ADB 目标端口对齐为 ZCarlink 协议端口 (52888) */
    p->adb_tcp_port = (cfg->wifi_port > 0) ? cfg->wifi_port : 52888;
    strncpy(p->cfg_dev_name, cfg->usb_device, sizeof(p->cfg_dev_name) - 1);
    p->baud_rate = cfg->usb_baud_rate;

    /* 启动时自动注册 adb_driver.dll，并按配置临时停用其它互联软件的 ADB 驱动 */
    adb_ensure_driver_registered(cfg->disable_foreign_adb);

    p->q_thread = CreateThread(NULL, 16384, usb_adb_tx_thread, p, 0, NULL);
    if (p->q_thread) {
        /* 发送线程略高优先级，保证触控及时抢到驱动临界区 */
        SetThreadPriority(p->q_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    } else {
        ce_boot_log("USB: tx thread create failed");
    }

    /* 即使启动时手机尚未插线，也返回 0 保持热插拔轮询线程存活 */
    if (probe_usb_devices(t) != 0) {
        t->state = CE_LINK_LISTENING;
        strcpy(t->peer_info, "USB Waiting Hot-Plug");
    }
    return 0;
}

static void usb_close_handle(USB_PRIV *p) {
    /* 持 tx_lock 同步重置并关闭句柄，杜绝异步发送线程在热拔插瞬间操作已关闭 HANDLE */
    EnterCriticalSection(&p->adb.tx_lock);
    adb_usb_reset(&p->adb);
    if (p->h_dev != INVALID_HANDLE_VALUE) {
        if (p->is_comm_dev) {
            PurgeComm(p->h_dev, PURGE_RXCLEAR | PURGE_TXCLEAR);
        }
        CloseHandle(p->h_dev);
        p->h_dev = INVALID_HANDLE_VALUE;
    }
    p->is_adb_dev  = 0;
    p->is_comm_dev = 0;
    LeaveCriticalSection(&p->adb.tx_lock);
    txq_reset(p);
}

static void usb_disconnect_client(CE_TRANSPORT *t) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    if (p->is_adb_dev && p->adb.cnxn_ready && p->h_dev != INVALID_HANDLE_VALUE) {
        /* 仅关闭当前 tcp 转发流，保留 ADB CNXN 认证态，手机端重开投屏秒连 */
        adb_usb_close_stream(&p->adb);
        txq_reset(p);
    } else {
        usb_close_handle(p);
    }
    t->state = CE_LINK_LISTENING;
}

static void usb_close(CE_TRANSPORT *t) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    p->q_stop = 1;
    if (p->q_event) SetEvent(p->q_event);
    if (p->q_thread) {
        WaitForSingleObject(p->q_thread, 1500);
        CloseHandle(p->q_thread);
        p->q_thread = NULL;
    }
    usb_close_handle(p);
    adb_ctx_destroy(&p->adb);
    if (p->q_event) { CloseHandle(p->q_event); p->q_event = NULL; }
    DeleteCriticalSection(&p->q_lock);
    adb_unregister_vendor_keys();
    t->state = CE_LINK_IDLE;
}

static int usb_accept(CE_TRANSPORT *t, uint32_t timeout_ms) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    COMSTAT cs;
    DWORD errs = 0;
    uint32_t start = GetTickCount();

    /* 1. 热插拔重探测: 手机插上 USB 线后自动发现 ADB1: */
    if (p->h_dev == INVALID_HANDLE_VALUE) {
        if (start - p->last_probe_tick >= 1200) {
            p->last_probe_tick = start;
            probe_usb_devices(t);
        }
        if (p->h_dev == INVALID_HANDLE_VALUE) {
            Sleep((timeout_ms < 250) ? timeout_ms : 250);
            return 0;
        }
    }

    /* 2. USB ADB 通道 (ADB1:): 执行 CNXN+AUTH 握手与 OPEN tcp:52888 */
    if (p->is_adb_dev) {
        int r;
        if (!p->adb.cnxn_ready) {
            if (adb_usb_handshake(&p->adb, p->h_dev) != 0) {
                usb_close_handle(p);
                Sleep(800);
                return 0;
            }
        }
        r = adb_usb_open_tcp(&p->adb, p->adb_tcp_port);
        if (r == 1) {
            txq_reset(p);
            t->state = CE_LINK_CONNECTED;
            sprintf(t->peer_info, "USB ADB (tcp:%u)", (unsigned int)p->adb_tcp_port);
            return 1;
        } else if (r < 0) {
            /* USB 线拔出或底层断连，关闭句柄等待下次热插拔 */
            usb_close_handle(p);
            Sleep(500);
            return 0;
        } else {
            /* 手机已通过 ADB 认证，等待用户在手机端打开 ZCarlink+ USB ADB 模式 */
            Sleep(700);
            return 0;
        }
    }

    /* 3. 串口模式 (仅限显式配置的 COMx:) */
    if (p->is_comm_dev) {
        while (GetTickCount() - start < timeout_ms) {
            if (ClearCommError(p->h_dev, &errs, &cs) && cs.cbInQue > 0) {
                t->state = CE_LINK_CONNECTED;
                return 1;
            }
            Sleep(30);
        }
        return 0;
    }

    /* 4. 原生流设备 (AOA1:) 打开即就绪 */
    t->state = CE_LINK_CONNECTED;
    return 1;
}

static int usb_send(CE_TRANSPORT *t, const uint8_t *buf, uint32_t len) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    DWORD written = 0;
    if (p->h_dev == INVALID_HANDLE_VALUE) return -1;
    if (p->is_adb_dev) {
        if (!p->adb.stream_open) return -1;
        if (p->q_thread) {
            return txq_push(p, buf, len);  /* 零阻塞入队 */
        }
        return adb_usb_stream_send(&p->adb, buf, len);
    }
    if (!WriteFile(p->h_dev, buf, len, &written, NULL)) {
        return -1;
    }
    return (int)written;
}

static int usb_recv(CE_TRANSPORT *t, uint8_t *buf, uint32_t max_len, uint32_t timeout_ms) {
    USB_PRIV *p = (USB_PRIV *)t->priv;
    DWORD got = 0;
    (void)timeout_ms;
    if (p->h_dev == INVALID_HANDLE_VALUE) return -1;
    if (p->is_adb_dev) {
        return adb_usb_stream_recv(&p->adb, buf, max_len);
    }
    if (!ReadFile(p->h_dev, buf, max_len, &got, NULL)) {
        return -1;
    }
    return (int)got;
}

static const CE_TRANSPORT_OPS g_usb_ops = {
    usb_open,
    usb_close,
    usb_accept,
    usb_send,
    usb_recv,
    usb_disconnect_client
};

int ce_transport_usb_init(CE_TRANSPORT *t) {
    if (!t) return -1;
    memset(t, 0, sizeof(*t));
    memset(&g_usb_priv, 0, sizeof(g_usb_priv));
    g_usb_priv.h_dev = INVALID_HANDLE_VALUE;
    t->type  = CE_LINK_USB;
    t->state = CE_LINK_IDLE;
    t->ops   = &g_usb_ops;
    t->priv  = &g_usb_priv;
    return 0;
}
