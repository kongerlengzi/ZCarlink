#include "adb_usb.h"
#include "adb_rsa_key.h"
#include "ce_ws2_dyn.h"

/* =========================================================================
 * 1. 全局 USB ADB 状态文本 (供 WinCE 主界面实时显示连接引导)
 * ========================================================================= */
static char g_adb_status[96] = "USB ADB: Waiting for phone (Enable USB Debugging)";

static void set_adb_status(ADB_USB_CTX *ctx, const char *msg) {
    if (msg) {
        strncpy(g_adb_status, msg, sizeof(g_adb_status) - 1);
        g_adb_status[sizeof(g_adb_status) - 1] = '\0';
        if (ctx) {
            strncpy(ctx->status_text, msg, sizeof(ctx->status_text) - 1);
            ctx->status_text[sizeof(ctx->status_text) - 1] = '\0';
        }
    }
}

void adb_get_global_status(char *out, size_t max_len) {
    if (!out || max_len == 0) return;
    strncpy(out, g_adb_status, max_len - 1);
    out[max_len - 1] = '\0';
}

/* =========================================================================
 * 2. 纯 C 1024/2048-bit Montgomery CRT RSA-2048 签名 (零外部加密库, ~10ms)
 * ========================================================================= */
#define N_LIMBS 32

static int bn_cmp(const uint32_t *a, const uint32_t *b, int n) {
    int i;
    for (i = n - 1; i >= 0; i--) {
        if (a[i] != b[i]) return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static uint32_t bn_sub(uint32_t *r, const uint32_t *a, const uint32_t *b, int n) {
    uint64_t borrow = 0;
    int i;
    for (i = 0; i < n; i++) {
        uint64_t av = a[i];
        uint64_t bv = (uint64_t)b[i] + borrow;
        if (av >= bv) {
            r[i] = (uint32_t)(av - bv);
            borrow = 0;
        } else {
            r[i] = (uint32_t)((1ULL << 32) + av - bv);
            borrow = 1;
        }
    }
    return (uint32_t)borrow;
}

static uint32_t bn_add(uint32_t *r, const uint32_t *a, const uint32_t *b, int n) {
    uint64_t carry = 0;
    int i;
    for (i = 0; i < n; i++) {
        uint64_t s = (uint64_t)a[i] + (uint64_t)b[i] + carry;
        r[i] = (uint32_t)s;
        carry = s >> 32;
    }
    return (uint32_t)carry;
}

/* CIOS Montgomery Multiplication: r = a * b * R^-1 mod mod (R = 2^1024) */
static void mont_mul(uint32_t r[N_LIMBS],
                     const uint32_t a[N_LIMBS],
                     const uint32_t b[N_LIMBS],
                     const uint32_t mod[N_LIMBS],
                     uint32_t m0inv) {
    uint32_t t[N_LIMBS + 2];
    int i, j;
    memset(t, 0, sizeof(t));

    for (i = 0; i < N_LIMBS; i++) {
        uint64_t carry = 0;
        uint32_t ai = a[i];
        uint32_t u;
        uint64_t sum;

        for (j = 0; j < N_LIMBS; j++) {
            sum = (uint64_t)t[j] + (uint64_t)ai * (uint64_t)b[j] + carry;
            t[j] = (uint32_t)sum;
            carry = sum >> 32;
        }
        sum = (uint64_t)t[N_LIMBS] + carry;
        t[N_LIMBS] = (uint32_t)sum;
        t[N_LIMBS + 1] = (uint32_t)(sum >> 32);

        u = t[0] * m0inv;
        carry = ((uint64_t)t[0] + (uint64_t)u * (uint64_t)mod[0]) >> 32;
        for (j = 1; j < N_LIMBS; j++) {
            sum = (uint64_t)t[j] + (uint64_t)u * (uint64_t)mod[j] + carry;
            t[j - 1] = (uint32_t)sum;
            carry = sum >> 32;
        }
        sum = (uint64_t)t[N_LIMBS] + carry;
        t[N_LIMBS - 1] = (uint32_t)sum;
        t[N_LIMBS] = t[N_LIMBS + 1] + (uint32_t)(sum >> 32);
        t[N_LIMBS + 1] = 0;
    }

    if (t[N_LIMBS] != 0 || bn_cmp(t, mod, N_LIMBS) >= 0) {
        bn_sub(r, t, mod, N_LIMBS);
    } else {
        memcpy(r, t, N_LIMBS * sizeof(uint32_t));
    }
}

/* Compute out = (msg_2048^exp) mod mod using Montgomery form */
static void rsa_crt_half(uint32_t out[N_LIMBS],
                         const uint32_t msg_lo[N_LIMBS],
                         const uint32_t msg_hi[N_LIMBS],
                         const uint32_t exp[N_LIMBS],
                         const uint32_t mod[N_LIMBS],
                         uint32_t m0inv,
                         const uint32_t r1[N_LIMBS],
                         const uint32_t rr[N_LIMBS],
                         const uint32_t r3[N_LIMBS]) {
    uint32_t lo_red[N_LIMBS], hi_red[N_LIMBS];
    uint32_t a_m[N_LIMBS], b_m[N_LIMBS], base_m[N_LIMBS];
    uint32_t acc[N_LIMBS], tmp[N_LIMBS];
    uint32_t one[N_LIMBS];
    int i, bit;

    /* Since mod > 2^1023, any 1024-bit half is < 2*mod, so at most 1 subtraction */
    if (bn_cmp(msg_lo, mod, N_LIMBS) >= 0) bn_sub(lo_red, msg_lo, mod, N_LIMBS);
    else memcpy(lo_red, msg_lo, sizeof(lo_red));

    if (bn_cmp(msg_hi, mod, N_LIMBS) >= 0) bn_sub(hi_red, msg_hi, mod, N_LIMBS);
    else memcpy(hi_red, msg_hi, sizeof(hi_red));

    /* a_m = msg_lo * R mod mod; b_m = msg_hi * R^2 mod mod = (msg_hi * 2^1024) * R mod mod */
    mont_mul(a_m, lo_red, rr, mod, m0inv);
    mont_mul(b_m, hi_red, r3, mod, m0inv);

    if (bn_add(base_m, a_m, b_m, N_LIMBS) || bn_cmp(base_m, mod, N_LIMBS) >= 0) {
        bn_sub(base_m, base_m, mod, N_LIMBS);
    }

    memcpy(acc, r1, sizeof(acc));
    for (i = N_LIMBS - 1; i >= 0; i--) {
        uint32_t w = exp[i];
        for (bit = 31; bit >= 0; bit--) {
            mont_mul(tmp, acc, acc, mod, m0inv);
            memcpy(acc, tmp, sizeof(acc));
            if ((w >> bit) & 1U) {
                mont_mul(tmp, acc, base_m, mod, m0inv);
                memcpy(acc, tmp, sizeof(acc));
            }
        }
    }

    memset(one, 0, sizeof(one));
    one[0] = 1;
    mont_mul(out, acc, one, mod, m0inv);
}

void adb_rsa_sign_token(const uint8_t token[20], uint8_t sig_out[256]) {
    /* Android adbd PKCS#1 v1.5 SHA-1 DigestInfo DER prefix (15 bytes) */
    static const uint8_t sha1_der[15] = {
        0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2B, 0x0E,
        0x03, 0x02, 0x1A, 0x05, 0x00, 0x04, 0x14
    };
    uint8_t em[256];
    uint32_t msg_lo[N_LIMBS], msg_hi[N_LIMBS];
    uint32_t m1[N_LIMBS], m2[N_LIMBS], diff[N_LIMBS], h[N_LIMBS];
    uint32_t sig[N_LIMBS * 2];
    int i, j;

    /* 构造 256 字节 PKCS#1 v1.5 Type 1 填充块 */
    em[0] = 0x00;
    em[1] = 0x01;
    memset(em + 2, 0xFF, 256 - 3 - 15 - 20);
    em[256 - 1 - 15 - 20] = 0x00;
    memcpy(em + 256 - 15 - 20, sha1_der, 15);
    memcpy(em + 256 - 20, token, 20);

    /* 大端 256B -> 两组 32-word 小端数组 (msg_lo: 低1024位, msg_hi: 高1024位) */
    for (i = 0; i < N_LIMBS; i++) {
        int off_lo = 256 - 4 - i * 4;
        int off_hi = 128 - 4 - i * 4;
        msg_lo[i] = ((uint32_t)em[off_lo] << 24) | ((uint32_t)em[off_lo + 1] << 16) |
                    ((uint32_t)em[off_lo + 2] << 8) | (uint32_t)em[off_lo + 3];
        msg_hi[i] = ((uint32_t)em[off_hi] << 24) | ((uint32_t)em[off_hi + 1] << 16) |
                    ((uint32_t)em[off_hi + 2] << 8) | (uint32_t)em[off_hi + 3];
    }

    rsa_crt_half(m1, msg_lo, msg_hi, g_adb_rsa_dp, g_adb_rsa_p,
                 ADB_RSA_P0INV, g_adb_rsa_r1_p, g_adb_rsa_rr_p, g_adb_rsa_r3_p);
    rsa_crt_half(m2, msg_lo, msg_hi, g_adb_rsa_dq, g_adb_rsa_q,
                 ADB_RSA_Q0INV, g_adb_rsa_r1_q, g_adb_rsa_rr_q, g_adb_rsa_r3_q);

    /* Garner 合并: p > q 故 m2 < p; diff = (m1 - m2) mod p; h = diff * qinv mod p */
    if (bn_cmp(m1, m2, N_LIMBS) >= 0) {
        bn_sub(diff, m1, m2, N_LIMBS);
    } else {
        uint32_t tmp[N_LIMBS];
        bn_sub(tmp, m2, m1, N_LIMBS);
        bn_sub(diff, g_adb_rsa_p, tmp, N_LIMBS);
    }
    mont_mul(h, diff, g_adb_rsa_qinv_r, g_adb_rsa_p, ADB_RSA_P0INV);

    /* sig = m2 + h * q (2048-bit) */
    memset(sig, 0, sizeof(sig));
    for (i = 0; i < N_LIMBS; i++) sig[i] = m2[i];

    for (i = 0; i < N_LIMBS; i++) {
        uint64_t carry = 0;
        uint32_t hi = h[i];
        for (j = 0; j < N_LIMBS; j++) {
            uint64_t s = (uint64_t)sig[i + j] + (uint64_t)hi * (uint64_t)g_adb_rsa_q[j] + carry;
            sig[i + j] = (uint32_t)s;
            carry = s >> 32;
        }
        j = i + N_LIMBS;
        while (carry && j < N_LIMBS * 2) {
            uint64_t s = (uint64_t)sig[j] + carry;
            sig[j] = (uint32_t)s;
            carry = s >> 32;
            j++;
        }
    }

    /* 小端 64-word -> 大端 256B */
    for (i = 0; i < N_LIMBS * 2; i++) {
        int off = 256 - 4 - i * 4;
        uint32_t w = sig[i];
        sig_out[off]     = (uint8_t)(w >> 24);
        sig_out[off + 1] = (uint8_t)(w >> 16);
        sig_out[off + 2] = (uint8_t)(w >> 8);
        sig_out[off + 3] = (uint8_t)(w);
    }
}

/* =========================================================================
 * 3. WinCE 6.0 自动注册 adb_driver.dll (全动态解析 RegAPI，零新增静态导入)
 * ========================================================================= */
#ifndef ADB_UNIT_TEST

typedef LONG (WINAPI *PFN_RegCreateKeyExW)(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD,
                                           REGSAM, LPSECURITY_ATTRIBUTES, PHKEY, LPDWORD);
typedef LONG (WINAPI *PFN_RegSetValueExW)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE *, DWORD);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);
typedef LONG (WINAPI *PFN_RegOpenKeyExW)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegEnumKeyExW)(HKEY, DWORD, LPWSTR, LPDWORD, LPDWORD, LPWSTR, LPDWORD, PFILETIME);
typedef LONG (WINAPI *PFN_RegQueryValueExW)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *PFN_RegDeleteKeyW)(HKEY, LPCWSTR);
typedef BOOL (WINAPI *PFN_CopyFileW)(LPCWSTR, LPCWSTR, BOOL);
typedef DWORD (WINAPI *PFN_GetFileSize)(HANDLE, LPDWORD);
typedef BOOL (WINAPI *PFN_DeactivateDevice)(HANDLE);
typedef HANDLE (WINAPI *PFN_ActivateDevice)(LPCWSTR, DWORD);
typedef BOOL (WINAPI *PFN_USBInstallDriver)(LPCWSTR);

#define BAIDU_ADB_DRIVER_SIZE 15360U
#define OUR_CLIENT_KEY L"Drivers\\USB\\ClientDrivers\\ADB_Class"

/* ---------- 动态注册表 API (不增加静态导入) ---------- */
typedef struct _REG_API {
    int                  loaded;
    PFN_RegCreateKeyExW  create;
    PFN_RegSetValueExW   set;
    PFN_RegCloseKey      close;
    PFN_RegOpenKeyExW    open;
    PFN_RegEnumKeyExW    enumk;
    PFN_RegQueryValueExW query;
    PFN_RegDeleteKeyW    del;
    PFN_CopyFileW        copy;
    PFN_GetFileSize      fsize;
    PFN_DeactivateDevice deact;
    PFN_ActivateDevice   act;
} REG_API;
static REG_API R;

static int reg_load(void) {
    HMODULE h;
    if (R.loaded) return R.open != NULL;
    R.loaded = 1;
    h = LoadLibraryW(L"coredll.dll");   /* coredll 常驻，句柄不释放 */
    if (!h) return 0;
    R.create = (PFN_RegCreateKeyExW)GetProcAddressW(h, L"RegCreateKeyExW");
    R.set    = (PFN_RegSetValueExW)GetProcAddressW(h, L"RegSetValueExW");
    R.close  = (PFN_RegCloseKey)GetProcAddressW(h, L"RegCloseKey");
    R.open   = (PFN_RegOpenKeyExW)GetProcAddressW(h, L"RegOpenKeyExW");
    R.enumk  = (PFN_RegEnumKeyExW)GetProcAddressW(h, L"RegEnumKeyExW");
    R.query  = (PFN_RegQueryValueExW)GetProcAddressW(h, L"RegQueryValueExW");
    R.del    = (PFN_RegDeleteKeyW)GetProcAddressW(h, L"RegDeleteKeyW");
    R.copy   = (PFN_CopyFileW)GetProcAddressW(h, L"CopyFileW");
    R.fsize  = (PFN_GetFileSize)GetProcAddressW(h, L"GetFileSize");
    R.deact  = (PFN_DeactivateDevice)GetProcAddressW(h, L"DeactivateDevice");
    R.act    = (PFN_ActivateDevice)GetProcAddressW(h, L"ActivateDevice");
    return (R.open && R.close && R.query) ? 1 : 0;
}

static int reg_get_dw(const WCHAR *path, const WCHAR *val, DWORD *out) {
    HKEY hk;
    DWORD type = 0, bytes = sizeof(DWORD), v = 0;
    int ok = 0;
    *out = 0;
    if (!reg_load()) return 0;
    if (R.open(HKEY_LOCAL_MACHINE, path, 0, 0, &hk) != ERROR_SUCCESS) return 0;
    if (R.query(hk, val, NULL, &type, (LPBYTE)&v, &bytes) == ERROR_SUCCESS && type == REG_DWORD) {
        *out = v;
        ok = 1;
    }
    R.close(hk);
    return ok;
}

static int reg_get_sz(const WCHAR *path, const WCHAR *val, WCHAR *out, DWORD cch) {
    HKEY hk;
    DWORD type = 0, bytes = (cch - 1) * sizeof(WCHAR);
    int ok = 0;
    out[0] = 0;
    if (!reg_load()) return 0;
    if (R.open(HKEY_LOCAL_MACHINE, path, 0, 0, &hk) != ERROR_SUCCESS) return 0;
    if (R.query(hk, val, NULL, &type, (LPBYTE)out, &bytes) == ERROR_SUCCESS && type == REG_SZ) {
        out[bytes / sizeof(WCHAR) < cch ? bytes / sizeof(WCHAR) : cch - 1] = 0;
        ok = 1;
    } else {
        out[0] = 0;
    }
    R.close(hk);
    return ok;
}

static WCHAR wlow(WCHAR c) { return (c >= L'A' && c <= L'Z') ? (WCHAR)(c + 32) : c; }
static int wieq(const WCHAR *a, const WCHAR *b) {
    while (*a && *b) { if (wlow(*a) != wlow(*b)) return 0; a++; b++; }
    return *a == *b;
}
static int wicontains(const WCHAR *s, const WCHAR *sub) {
    const WCHAR *p;
    for (; *s; s++) {
        const WCHAR *q = sub;
        for (p = s; *p && *q && wlow(*p) == wlow(*q); p++, q++) {}
        if (!*q) return 1;
    }
    return 0;
}
static const WCHAR *wbasename(const WCHAR *p) {
    const WCHAR *b = p;
    for (; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    return b;
}
static void w2a(const WCHAR *w, char *a, int n) {
    int i;
    for (i = 0; i < n - 1 && w[i]; i++) a[i] = (w[i] < 128) ? (char)w[i] : '?';
    a[i] = 0;
}

static int file_exists_w(const WCHAR *path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return 1;
    }
    return 0;
}

static DWORD file_size_w(const WCHAR *path) {
    DWORD sz = 0xFFFFFFFFU;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return sz;
    if (reg_load() && R.fsize) sz = R.fsize(h, NULL);
    CloseHandle(h);
    return sz;
}

static size_t wlen_u(const WCHAR *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

/* =========================================================================
 * 3a. 已激活设备扫描 (HKLM\Drivers\Active): 识别 ADBn: 归属哪个驱动
 *     百度 adb_driver.dll 激活时使用的注册表键固定为 Drivers\USB\ClientDrivers\ADB_Class，
 *     其它互联软件 (如 EasyConnected 的 ADB_Driver.dll / ADBT.dll) 会用不同的键。
 * ========================================================================= */
typedef struct _ADB_DEV_INFO {
    char  name[8];      /* "ADB1:" */
    int   ours;
    DWORD hnd;          /* Drivers\Active\XX 的 Hnd，用于卸载残留第三方驱动 */
    char  key[96];
    char  dll[96];
} ADB_DEV_INFO;

static ADB_DEV_INFO g_adb_devs[10];
static int          g_adb_dev_count = 0;
static char         g_adb_dev_sig[160] = "";

/* 全量 Drivers\Active 变化监控：实时记录插拔手机时系统新增/移除的任何设备 */
#define MAX_ACTIVE_SNAP 64
static char g_prev_active[MAX_ACTIVE_SNAP][12];
static int  g_prev_active_count = -1;

static int name_in_list(char list[][12], int count, const char *name) {
    int i;
    for (i = 0; i < count; i++) {
        if (strcmp(list[i], name) == 0) return 1;
    }
    return 0;
}

int adb_refresh_active_devices(void) {
    HKEY hk;
    DWORD i;
    WCHAR sub[32], path[64], name[16], key[128], dll[128];
    char sig[160];
    static char cur_names[MAX_ACTIVE_SNAP][12];
    static char cur_keys[MAX_ACTIVE_SNAP][80];
    static char cur_dlls[MAX_ACTIVE_SNAP][48];
    int cur_cnt = 0;
    int n = 0;

    g_adb_dev_count = 0;
    if (!reg_load() || !R.enumk) return 0;
    if (R.open(HKEY_LOCAL_MACHINE, L"Drivers\\Active", 0, 0, &hk) != ERROR_SUCCESS) return 0;
    for (i = 0; i < 256; i++) {
        DWORD cch = 32;
        char aname[16];
        if (R.enumk(hk, i, sub, &cch, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        swprintf(path, L"Drivers\\Active\\%s", sub);
        if (!reg_get_sz(path, L"Name", name, 16)) continue;
        reg_get_sz(path, L"Key", key, 128);
        dll[0] = 0;
        if (key[0]) {
            if (!reg_get_sz(key, L"Dll", dll, 128)) reg_get_sz(key, L"DLL", dll, 128);
        }
        w2a(name, aname, sizeof(aname));
        if (cur_cnt < MAX_ACTIVE_SNAP) {
            strncpy(cur_names[cur_cnt], aname, 11);
            cur_names[cur_cnt][11] = 0;
            w2a(key, cur_keys[cur_cnt], sizeof(cur_keys[cur_cnt]));
            w2a(dll, cur_dlls[cur_cnt], sizeof(cur_dlls[cur_cnt]));
            cur_cnt++;
        }
        if (n < 10 && wlow(name[0]) == L'a' && wlow(name[1]) == L'd' && wlow(name[2]) == L'b') {
            strncpy(g_adb_devs[n].name, aname, sizeof(g_adb_devs[n].name) - 1);
            g_adb_devs[n].name[sizeof(g_adb_devs[n].name) - 1] = 0;
            w2a(key, g_adb_devs[n].key, sizeof(g_adb_devs[n].key));
            w2a(dll, g_adb_devs[n].dll, sizeof(g_adb_devs[n].dll));
            g_adb_devs[n].ours = wieq(key, OUR_CLIENT_KEY);
            g_adb_devs[n].hnd  = 0;
            reg_get_dw(path, L"Hnd", &g_adb_devs[n].hnd);
            n++;
        }
    }
    R.close(hk);
    g_adb_dev_count = n;

    /* 首次扫描仅记录 USB 相关已激活驱动；之后任何设备增删实时记录 */
    if (g_prev_active_count < 0) {
        char usb_list[200];
        int k;
        usb_list[0] = 0;
        for (k = 0; k < cur_cnt; k++) {
            if (strstr(cur_keys[k], "USB") || strstr(cur_keys[k], "usb") ||
                strncmp(cur_names[k], "HCD", 3) == 0 || strncmp(cur_names[k], "EHC", 3) == 0 ||
                strncmp(cur_names[k], "OHC", 3) == 0 || strncmp(cur_names[k], "UFN", 3) == 0 ||
                strncmp(cur_names[k], "ADB", 3) == 0 || strncmp(cur_names[k], "DSK", 3) == 0 ||
                strncmp(cur_names[k], "RND", 3) == 0 || strncmp(cur_names[k], "NDS", 3) == 0) {
                if (strlen(usb_list) + strlen(cur_names[k]) + 2 < sizeof(usb_list)) {
                    if (usb_list[0]) strcat(usb_list, ",");
                    strcat(usb_list, cur_names[k]);
                }
            }
        }
        {
            char m[230];
            sprintf(m, "USB-XRAY Active(total=%d): [%s]", cur_cnt, usb_list);
            ce_boot_log(m);
        }
    } else {
        int k;
        for (k = 0; k < cur_cnt; k++) {
            if (!name_in_list(g_prev_active, g_prev_active_count, cur_names[k])) {
                char m[200];
                sprintf(m, "USB-XRAY Active ADDED: %s key=%s dll=%s",
                        cur_names[k], cur_keys[k], cur_dlls[k]);
                ce_boot_log(m);
            }
        }
        for (k = 0; k < g_prev_active_count; k++) {
            if (!name_in_list(cur_names, cur_cnt, g_prev_active[k])) {
                char m[96];
                sprintf(m, "USB-XRAY Active REMOVED: %s", g_prev_active[k]);
                ce_boot_log(m);
            }
        }
    }
    {
        int k;
        g_prev_active_count = cur_cnt;
        for (k = 0; k < cur_cnt; k++) strcpy(g_prev_active[k], cur_names[k]);
    }

    /* 仅在变化时记日志，避免刷屏 */
    sig[0] = 0;
    for (i = 0; i < (DWORD)n; i++) {
        if (strlen(sig) + 12 < sizeof(sig)) {
            strcat(sig, g_adb_devs[i].name);
            strcat(sig, g_adb_devs[i].ours ? "+" : "-");
        }
    }
    if (strcmp(sig, g_adb_dev_sig) != 0) {
        strcpy(g_adb_dev_sig, sig);
        if (n == 0) {
            ce_boot_log("ADB: no ADBn: device active (phone not attached / USB debugging off)");
        }
        for (i = 0; i < (DWORD)n; i++) {
            char m[240];
            sprintf(m, "ADB: Active %s owner=%s key=%s dll=%s", g_adb_devs[i].name,
                    g_adb_devs[i].ours ? "ZCarlink(adb_driver)" : "FOREIGN",
                    g_adb_devs[i].key, g_adb_devs[i].dll);
            ce_boot_log(m);
        }
    }
    return n;
}

/* 返回 1: 找到属于本程序驱动的 ADBn:；out 填设备名 */
int adb_find_our_device(char *out, int n) {
    int i;
    for (i = 0; i < g_adb_dev_count; i++) {
        if (g_adb_devs[i].ours) {
            strncpy(out, g_adb_devs[i].name, n - 1);
            out[n - 1] = 0;
            return 1;
        }
    }
    return 0;
}

/* 返回 1: 该设备名确认属于其它软件的驱动 (绝不能打开) */
int adb_device_is_foreign(const char *name) {
    int i;
    for (i = 0; i < g_adb_dev_count; i++) {
        if (strcmp(g_adb_devs[i].name, name) == 0) return !g_adb_devs[i].ours;
    }
    return 0;
}

/* =========================================================================
 * 3b. 其它互联软件 ADB 驱动冲突处理 (LoadClients 下非 ADB_Class 的 ADB 类驱动)
 *     例: EasyConnected 注册的 255_66_1\ADB_Driver、Default\Default\Default\ADBT(通配所有 USB 设备)
 *     它们会抢先接管手机，导致百度 adb_driver.dll 收不到手机。
 *     运行期间临时删除并备份，退出时原样恢复。
 * ========================================================================= */
#define MAX_FOREIGN 32
typedef struct _FOREIGN_KEY {
    WCHAR path[160];
    WCHAR dll[128];
} FOREIGN_KEY;
static FOREIGN_KEY g_foreign[MAX_FOREIGN];
static int         g_foreign_count = 0;
static int         g_foreign_removed = 0;

static void scan_loadclients(const WCHAR *path, int depth) {
    HKEY hk;
    DWORD i;
    WCHAR sub[64], child[160], dll[128];
    if (depth > 4 || g_foreign_count >= MAX_FOREIGN) return;
    if (R.open(HKEY_LOCAL_MACHINE, path, 0, 0, &hk) != ERROR_SUCCESS) return;
    for (i = 0; i < 512 && g_foreign_count < MAX_FOREIGN; i++) {
        DWORD cch = 64;
        if (R.enumk(hk, i, sub, &cch, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (wlen_u(path) + wlen_u(sub) + 2 >= 160) continue;
        swprintf(child, L"%s\\%s", path, sub);
        dll[0] = 0;
        if (reg_get_sz(child, L"DLL", dll, 128) || reg_get_sz(child, L"Dll", dll, 128)) {
            /* 驱动叶子键: 键名不是 ADB_Class 且:
             *   - 键名或 DLL 名含 adb (如 EasyConnected 的 ADB_Driver / ADBT)
             *   - 或为 SiRF 车机原厂 PhoneLink 抢占键 (PL_Class / PLA_Class，与百度 CECarLife.exe 一致)
             *   - 或位于 Default\Default\Default 下通配所有 USB 设备的第三方拦截键 */
            int is_default_wildcard = wieq(path, L"Drivers\\USB\\LoadClients\\Default\\Default\\Default");
            if (!wieq(sub, L"ADB_Class") &&
                (wicontains(sub, L"adb") || wicontains(wbasename(dll), L"adb") ||
                 wieq(sub, L"PL_Class") || wieq(sub, L"PLA_Class") ||
                 is_default_wildcard)) {
                wcscpy(g_foreign[g_foreign_count].path, child);
                wcscpy(g_foreign[g_foreign_count].dll, dll);
                g_foreign_count++;
            }
        } else {
            scan_loadclients(child, depth + 1);
        }
    }
    R.close(hk);
}

int adb_disable_foreign_drivers(void) {
    int i, removed = 0;
    if (!reg_load() || !R.enumk || !R.del) return 0;
    g_foreign_count = 0;
    scan_loadclients(L"Drivers\\USB\\LoadClients", 1);
    for (i = 0; i < g_foreign_count; i++) {
        if (R.del(HKEY_LOCAL_MACHINE, g_foreign[i].path) == ERROR_SUCCESS) {
            removed++;
        }
    }
    g_foreign_removed = removed;
    {
        char m[160];
        if (g_foreign_count == 0) {
            ce_boot_log("ADB: no foreign ADB driver keys found");
        } else {
            char first_d[80];
            w2a(g_foreign[0].dll, first_d, sizeof(first_d));
            sprintf(m, "ADB: Disabled %d/%d foreign ADB keys (e.g. %s)",
                    removed, g_foreign_count, first_d);
            ce_boot_log(m);
        }
    }
    return removed;
}

void adb_restore_foreign_drivers(void) {
    int i, restored = 0;
    if (!g_foreign_removed || !reg_load() || !R.create || !R.set) return;
    for (i = 0; i < g_foreign_count; i++) {
        HKEY hk;
        DWORD disp = 0;
        if (R.create(HKEY_LOCAL_MACHINE, g_foreign[i].path, 0, NULL, 0, 0, NULL, &hk, &disp) == ERROR_SUCCESS) {
            R.set(hk, L"DLL", 0, REG_SZ, (const BYTE *)g_foreign[i].dll,
                  (DWORD)((wlen_u(g_foreign[i].dll) + 1) * sizeof(WCHAR)));
            R.close(hk);
            restored++;
        }
    }
    g_foreign_removed = 0;
    if (restored) ce_boot_log("ADB: Foreign USB driver keys restored on exit");
}

int adb_foreign_count(void) { return g_foreign_removed; }

/* 百度 CECarLife v3 内置 79 个 + 现代安卓新厂商 VID (一加 10864 / vivo 11669 / 荣耀 13477 / 魅族 10821 / Nothing 10608) */
static const uint16_t g_adb_vids[] = {
    1008, 1020, 1032, 1033, 1044, 1105, 1137, 1154, 1161, 1207, 1221, 1242, 1245, 1256,
    1282, 1329, 1356, 1478, 1662, 2334, 2352, 2389, 2821, 2996, 3118, 3504, 3705, 3725,
    3868, 4046, 4100, 4251, 4265, 4633, 4817, 5730, 5845, 6127, 6353, 6473, 6565, 6610,
    7054, 7099, 7433, 7493, 7501, 7569, 7580, 7813, 7871, 7994, 8019, 8198, 8222, 8320,
    8470, 8711, 8759, 8791, 8888, 8921, 8980, 9024, 9248, 9443, 9699, 10007, 10013, 10294,
    10518, 10608, 10623, 10665, 10724, 10821, 10825, 10864, 11379, 11669, 13477, 16700, 32903, 57408
};
#define ADB_VID_COUNT (sizeof(g_adb_vids) / sizeof(g_adb_vids[0]))
static uint8_t g_adb_vid_created[ADB_VID_COUNT];

void adb_unregister_vendor_keys(void) {
    int i, removed = 0;
    WCHAR kpath[96];
    if (reg_load() && R.del) {
        for (i = 0; i < (int)ADB_VID_COUNT; i++) {
            if (g_adb_vid_created[i] & 1U) {
                swprintf(kpath, L"Drivers\\USB\\LoadClients\\%u\\0\\Default\\ADB_Class",
                         (unsigned int)g_adb_vids[i]);
                if (R.del(HKEY_LOCAL_MACHINE, kpath) == ERROR_SUCCESS) removed++;
            }
            if (g_adb_vid_created[i] & 2U) {
                swprintf(kpath, L"Drivers\\USB\\LoadClients\\%u\\Default\\Default\\ADB_Class",
                         (unsigned int)g_adb_vids[i]);
                if (R.del(HKEY_LOCAL_MACHINE, kpath) == ERROR_SUCCESS) removed++;
            }
            g_adb_vid_created[i] = 0;
        }
    }
    if (removed > 0) ce_boot_log("ADB: Removed temporary vendor keys on exit");
    adb_restore_foreign_drivers();
}

int adb_ensure_driver_registered(int disable_foreign) {
    WCHAR exe_dll[260];
    WCHAR *slash;
    const WCHAR *use_dll = NULL;
    HKEY hk = NULL;
    DWORD disp = 0;
    DWORD our_index = 1;
    int have_local = 0;

    if (!reg_load() || !R.create || !R.set) {
        ce_boot_log("ADB: registry API unavailable");
        return -1;
    }

    /* 0. 记录接管前的现状 (用于诊断) */
    adb_refresh_active_devices();

    if (GetModuleFileNameW(NULL, exe_dll, 240) > 0) {
        slash = wcsrchr(exe_dll, L'\\');
        if (slash) {
            wcscpy(slash + 1, L"adb_driver.dll");
            have_local = file_exists_w(exe_dll);
        }
    }

    /* 1. 统一把同目录 adb_driver.dll (支持自研开源驱动与兼容驱动) 同步到 \Windows\adb_driver.dll，
     *    注册表 Dll 值写短名 "adb_driver.dll"，与 WinCE USBD RegisterClientSettings 规范一致。
     *    若检测到同目录驱动版本变化，先自动 DeactivateDevice 释放旧版 ADB1:，免重启车机热替换！ */
    {
        DWORD wsz = file_size_w(L"\\Windows\\adb_driver.dll");
        DWORD local_sz = have_local ? file_size_w(exe_dll) : 0xFFFFFFFFU;
        if (have_local && local_sz != 0xFFFFFFFFU && wsz == local_sz) {
            use_dll = L"adb_driver.dll";
        } else if (have_local && R.copy) {
            if (wsz != 0xFFFFFFFFU && R.deact) {
                int i, deact_ours = 0;
                for (i = 0; i < g_adb_dev_count; i++) {
                    if (g_adb_devs[i].ours && g_adb_devs[i].hnd != 0) {
                        BOOL ok = R.deact((HANDLE)(uintptr_t)g_adb_devs[i].hnd);
                        char m[128];
                        sprintf(m, "ADB: DeactivateDevice old %s for update (hnd=0x%lX) -> %s",
                                g_adb_devs[i].name, (unsigned long)g_adb_devs[i].hnd,
                                ok ? "OK" : "FAILED");
                        ce_boot_log(m);
                        if (ok) deact_ours = 1;
                    }
                }
                if (deact_ours) {
                    Sleep(200);
                    adb_refresh_active_devices();
                }
            }
            if (R.copy(exe_dll, L"\\Windows\\adb_driver.dll", FALSE)) {
                ce_boot_log(wsz == 0xFFFFFFFFU ? "ADB: Copied adb_driver.dll to \\Windows\\"
                                               : "ADB: Updated \\Windows\\adb_driver.dll from local folder");
                use_dll = L"adb_driver.dll";
            } else {
                ce_boot_log("ADB: copy to \\Windows failed (in use?), using exe folder path");
                use_dll = exe_dll;
            }
        } else if (have_local) {
            use_dll = exe_dll;
        } else if (wsz != 0xFFFFFFFFU) {
            use_dll = L"adb_driver.dll";
        }
    }
    if (!use_dll) {
        ce_boot_log("ADB: adb_driver.dll not found next to exe or \\Windows\\");
        return -1;
    }

    /* 2. 其它互联软件的 ADB 驱动会抢占手机，运行期间临时停用 */
    if (disable_foreign) adb_disable_foreign_drivers();

    /* 3. 关键修复: 百度 adb_driver.dll 内部硬编码检查 "ADB1:"，若第三方残留 ADB1: 未卸载，
     *    它永远不会创建 ADB2:！这里主动调用 DeactivateDevice 卸载残留的第三方 ADB1:，并固定使用 Index=1。 */
    if (disable_foreign && R.deact) {
        int i, deact_any = 0;
        for (i = 0; i < g_adb_dev_count; i++) {
            if (!g_adb_devs[i].ours && g_adb_devs[i].hnd != 0) {
                BOOL ok = R.deact((HANDLE)(uintptr_t)g_adb_devs[i].hnd);
                char m[128];
                sprintf(m, "ADB: DeactivateDevice foreign %s (hnd=0x%lX) -> %s",
                        g_adb_devs[i].name, (unsigned long)g_adb_devs[i].hnd,
                        ok ? "OK" : "FAILED");
                ce_boot_log(m);
                if (ok) deact_any = 1;
            }
        }
        if (deact_any) {
            Sleep(150);
            adb_refresh_active_devices();
        }
    }
    our_index = 1;

    {
        static const WCHAR prefix[] = L"ADB";
        DWORD dll_bytes = (DWORD)((wlen_u(use_dll) + 1) * sizeof(WCHAR));
        char m[200], a[128];

        if (R.create(HKEY_LOCAL_MACHINE, OUR_CLIENT_KEY, 0, NULL, 0, 0, NULL, &hk, &disp) == ERROR_SUCCESS) {
            R.set(hk, L"Dll", 0, REG_SZ, (const BYTE *)use_dll, dll_bytes);
            R.set(hk, L"Prefix", 0, REG_SZ, (const BYTE *)prefix, sizeof(prefix));
            R.set(hk, L"Index", 0, REG_DWORD, (const BYTE *)&our_index, sizeof(our_index));
            R.close(hk);
            hk = NULL;
        }
        if (R.create(HKEY_LOCAL_MACHINE,
                     L"Drivers\\USB\\LoadClients\\Default\\Default\\255_66_1\\ADB_Class",
                     0, NULL, 0, 0, NULL, &hk, &disp) == ERROR_SUCCESS) {
            R.set(hk, L"Dll", 0, REG_SZ, (const BYTE *)use_dll, dll_bytes);
            R.close(hk);
            hk = NULL;
        }
        w2a(use_dll, a, sizeof(a));
        sprintf(m, "ADB: Registered ClientDrivers + LoadClients(255_66_1), Dll=%s Index=%lu",
                a, (unsigned long)our_index);
        ce_boot_log(m);

        /* 4. 厂商级匹配键: 同时覆盖 bDeviceClass=0 (\0\Default) 与 bDeviceClass=0xEF/IAD (\Default\Default) */
        {
            int i, created = 0;
            WCHAR kpath[96];
            for (i = 0; i < (int)ADB_VID_COUNT; i++) {
                swprintf(kpath, L"Drivers\\USB\\LoadClients\\%u\\0\\Default\\ADB_Class",
                         (unsigned int)g_adb_vids[i]);
                disp = 0;
                if (R.create(HKEY_LOCAL_MACHINE, kpath, 0, NULL, 0, 0, NULL, &hk, &disp) == ERROR_SUCCESS) {
                    R.set(hk, L"Dll", 0, REG_SZ, (const BYTE *)use_dll, dll_bytes);
                    R.close(hk);
                    hk = NULL;
                    if (disp == REG_CREATED_NEW_KEY) {
                        g_adb_vid_created[i] |= 1U;
                        created++;
                    }
                }
                swprintf(kpath, L"Drivers\\USB\\LoadClients\\%u\\Default\\Default\\ADB_Class",
                         (unsigned int)g_adb_vids[i]);
                disp = 0;
                if (R.create(HKEY_LOCAL_MACHINE, kpath, 0, NULL, 0, 0, NULL, &hk, &disp) == ERROR_SUCCESS) {
                    R.set(hk, L"Dll", 0, REG_SZ, (const BYTE *)use_dll, dll_bytes);
                    R.close(hk);
                    hk = NULL;
                    if (disp == REG_CREATED_NEW_KEY) {
                        g_adb_vid_created[i] |= 2U;
                        created++;
                    }
                }
            }
            sprintf(m, "ADB: Vendor keys ready (%d VIDs x2, %d newly created)", (int)ADB_VID_COUNT, created);
            ce_boot_log(m);
        }
    }

    /* 5. 记录当前 WinCE USB LoadClients\Default\Default 与已激活 USB 类设备，便于排查驱动抢占 */
    if (R.enumk) {
        HKEY hk2;
        DWORD idx2;
        WCHAR sub[48];
        char summary[180];
        summary[0] = 0;
        if (R.open(HKEY_LOCAL_MACHINE, L"Drivers\\USB\\LoadClients\\Default\\Default", 0, 0, &hk2) == ERROR_SUCCESS) {
            for (idx2 = 0; idx2 < 32; idx2++) {
                DWORD cch = 48;
                char a[48];
                if (R.enumk(hk2, idx2, sub, &cch, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
                w2a(sub, a, sizeof(a));
                if (strlen(summary) + strlen(a) + 2 < sizeof(summary)) {
                    if (summary[0]) strcat(summary, ",");
                    strcat(summary, a);
                }
            }
            R.close(hk2);
        }
        {
            char m[210];
            sprintf(m, "USB-XRAY LoadClients\\Default\\Default: [%s]", summary);
            ce_boot_log(m);
        }
        /* 同时记录 Default\Default\Default 下的通配驱动以及当前所有已激活 USB 设备 */
        summary[0] = 0;
        if (R.open(HKEY_LOCAL_MACHINE, L"Drivers\\USB\\LoadClients\\Default\\Default\\Default", 0, 0, &hk2) == ERROR_SUCCESS) {
            for (idx2 = 0; idx2 < 16; idx2++) {
                DWORD cch = 48;
                char a[48];
                if (R.enumk(hk2, idx2, sub, &cch, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
                w2a(sub, a, sizeof(a));
                if (strlen(summary) + strlen(a) + 2 < sizeof(summary)) {
                    if (summary[0]) strcat(summary, ",");
                    strcat(summary, a);
                }
            }
            R.close(hk2);
        }
        {
            char m[210];
            sprintf(m, "USB-XRAY Default\\Default\\Default: [%s]", summary);
            ce_boot_log(m);
        }
    }

    /* 6. 与百度 CECarLife.exe 一致: 若 ADB1: 尚未在 Drivers\Active 中激活，主动调用 ActivateDevice
     *    把 adb_driver.dll 载入内核并创建 EVENT_ADB_USB_IN / ADB1: 流设备 */
    {
        char ours[8];
        if (!adb_find_our_device(ours, sizeof(ours)) && R.act) {
            HANDLE hAct = R.act(OUR_CLIENT_KEY, 0);
            char m[128];
            if (hAct) {
                sprintf(m, "ADB: ActivateDevice(ADB_Class) -> OK (hnd=0x%lX)", (unsigned long)(uintptr_t)hAct);
            } else {
                sprintf(m, "ADB: ActivateDevice(ADB_Class) -> FAILED (err=%lu)", (unsigned long)GetLastError());
            }
            ce_boot_log(m);
            Sleep(100);
            adb_refresh_active_devices();
        }
    }

    /* 7. 调用驱动自带 USBInstallDriver 完成标准注册 (失败不影响上面的手动注册) */
    {
        HMODULE h_adb = LoadLibraryW(use_dll);
        if (h_adb) {
            PFN_USBInstallDriver pInstall =
                (PFN_USBInstallDriver)GetProcAddressW(h_adb, L"USBInstallDriver");
            if (pInstall) {
                BOOL ok = pInstall(use_dll);
                ce_boot_log(ok ? "ADB: USBInstallDriver OK" : "ADB: USBInstallDriver returned FALSE");
            }
            FreeLibrary(h_adb);
        } else {
            ce_boot_log("ADB: LoadLibrary(adb_driver) in user mode failed (normal on some ROMs)");
        }
    }
    return 0;
}

/* =========================================================================
 * 4. ADB 底层报文收发 (USB Bulk 512B ZLP 安全分包 + 线程安全 tx_lock)
 * ========================================================================= */
static uint32_t adb_checksum(const uint8_t *data, uint32_t len) {
    uint32_t sum = 0;
    uint32_t i;
    for (i = 0; i < len; i++) sum += data[i];
    return sum;
}

static DWORD g_last_wr_err = 0, g_last_wr_bytes = 0;
static int raw_write_all(HANDLE h, const uint8_t *buf, uint32_t len) {
    uint32_t sent = 0;
    int zero_retries = 0;
    while (sent < len) {
        DWORD w = 0;
        BOOL ok = WriteFile(h, buf + sent, len - sent, &w, NULL);
        if (!ok) {
            g_last_wr_err = GetLastError();
            g_last_wr_bytes = w;
            return -1;
        }
        if (w == 0) {
            if (++zero_retries >= 3) {
                g_last_wr_err = 0;
                g_last_wr_bytes = 0;
                return -1;
            }
            Sleep(15);
            continue;
        }
        zero_retries = 0;
        sent += (uint32_t)w;
    }
    return 0;
}

static int raw_read_exact(HANDLE h, uint8_t *buf, uint32_t len) {
    uint32_t got = 0;
    int idle_timeouts = 0;
    while (got < len) {
        DWORD r = 0;
        BOOL ok = ReadFile(h, buf + got, len - got, &r, NULL);
        if (!ok) {
            /* 真正的 USB 拔出或内核驱动错误 */
            return -1;
        }
        if (r == 0) {
            /* 百度 adb_driver.dll 每次 URB 读超时 1000ms 会返回 TRUE 且 r==0，绝非断线!
             * 容忍最高 20 秒静默 / 10 秒包中停顿 (兼容手机打开高像素相机 ISP 启动时的 CPU/USB 瞬时抢占) */
            int max_idle = (got == 0) ? 20 : 10;
            if (++idle_timeouts >= max_idle) {
                return -1;
            }
            Sleep(1);
            continue;
        }
        idle_timeouts = 0;
        got += (uint32_t)r;
    }
    return 0;
}

static int adb_send_packet(ADB_USB_CTX *ctx, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                           const uint8_t *data, uint32_t len) {
    ADB_HEADER hdr;
    int rc = 0;

    if (!ctx || ctx->h_dev == INVALID_HANDLE_VALUE) return -1;

    hdr.command     = cmd;
    hdr.arg0        = arg0;
    hdr.arg1        = arg1;
    hdr.data_length = len;
    hdr.data_check  = (data && len > 0) ? adb_checksum(data, len) : 0;
    hdr.magic       = cmd ^ 0xFFFFFFFFU;

    EnterCriticalSection(&ctx->tx_lock);
    if (raw_write_all(ctx->h_dev, (const uint8_t *)&hdr, 24) != 0) {
        rc = -1;
    } else if (data && len > 0) {
        if (raw_write_all(ctx->h_dev, data, len) != 0) {
            rc = -1;
        }
    }
    LeaveCriticalSection(&ctx->tx_lock);
    return rc;
}

static int adb_recv_packet(ADB_USB_CTX *ctx, ADB_HEADER *hdr, uint8_t *payload_buf, uint32_t buf_cap) {
    if (!ctx || ctx->h_dev == INVALID_HANDLE_VALUE || !hdr) return -1;
    if (raw_read_exact(ctx->h_dev, (uint8_t *)hdr, 24) != 0) return -1;
    if (hdr->magic != (hdr->command ^ 0xFFFFFFFFU)) return -1;
    if (hdr->data_length > 0) {
        if (hdr->data_length <= buf_cap && payload_buf) {
            if (raw_read_exact(ctx->h_dev, payload_buf, hdr->data_length) != 0) return -1;
        } else {
            /* 丢弃超长负载防止同步错位 */
            uint8_t junk[256];
            uint32_t rem = hdr->data_length;
            while (rem > 0) {
                uint32_t chunk = (rem > sizeof(junk)) ? (uint32_t)sizeof(junk) : rem;
                if (raw_read_exact(ctx->h_dev, junk, chunk) != 0) return -1;
                rem -= chunk;
            }
            return -2;
        }
    }
    return 0;
}

void adb_ctx_init(ADB_USB_CTX *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->h_dev         = INVALID_HANDLE_VALUE;
    ctx->maxdata       = ADB_MAXDATA;
    ctx->local_id      = 1;
    ctx->shell_next_id = 1000;
    InitializeCriticalSection(&ctx->tx_lock);
    InitializeCriticalSection(&ctx->wrte_lock);
}

void adb_ctx_destroy(ADB_USB_CTX *ctx) {
    if (!ctx) return;
    adb_usb_reset(ctx);
    DeleteCriticalSection(&ctx->wrte_lock);
    DeleteCriticalSection(&ctx->tx_lock);
}

void adb_usb_reset(ADB_USB_CTX *ctx) {
    if (!ctx) return;
    ctx->cnxn_ready  = 0;
    ctx->stream_open = 0;
    ctx->remote_id   = 0;
    ctx->rx_head     = 0;
    ctx->rx_tail     = 0;
    ctx->h_dev       = INVALID_HANDLE_VALUE;
    InterlockedExchange(&ctx->tx_ready, 0);
}

void adb_usb_close_stream(ADB_USB_CTX *ctx) {
    if (!ctx) return;
    if (ctx->stream_open && ctx->h_dev != INVALID_HANDLE_VALUE) {
        adb_send_packet(ctx, ADB_CMD_CLSE, ctx->local_id, ctx->remote_id, NULL, 0);
    }
    ctx->stream_open = 0;
    ctx->remote_id   = 0;
    ctx->rx_head     = 0;
    ctx->rx_tail     = 0;
    InterlockedExchange(&ctx->tx_ready, 0);
}

/* 执行 CNXN + RSA-2048 AUTH 握手 */
int adb_usb_handshake(ADB_USB_CTX *ctx, HANDLE h_dev) {
    static const char banner[] = "host::zcarlink";
    ADB_HEADER hdr;
    uint8_t *payload = ctx->rx_buf; /* 复用 16KB 接收缓冲，避免 4KB 栈占用 */
    int sent_sig = 0;
    int sent_pub = 0;
    int tries = 0;

    ctx->h_dev       = h_dev;
    ctx->cnxn_ready  = 0;
    ctx->stream_open = 0;
    ctx->rx_head     = 0;
    ctx->rx_tail     = 0;

    set_adb_status(ctx, "USB ADB: Handshaking with phone...");
    ce_boot_log("ADB: Sending CNXN");
    /* 向手机通告 16KB 最大负载: 手机端每个 WRTE 可携带 16KB，OKAY 往返次数减少 75%，USB 投屏帧率显著提升 */
    if (adb_send_packet(ctx, ADB_CMD_CNXN, ADB_VERSION, ADB_RX_BUF_SIZE,
                        (const uint8_t *)banner, (uint32_t)sizeof(banner)) != 0) {
        char m[160];
        /* 百度驱动 ADB_Write 在 "手机未被本驱动接管" 时立即返回 0 字节 */
        sprintf(m, "ADB: CNXN write failed (WriteFile %s, err=%lu, wrote=%lu) -> driver has no phone attached",
                g_last_wr_err ? "FALSE" : "TRUE", (unsigned long)g_last_wr_err, (unsigned long)g_last_wr_bytes);
        ce_boot_log(m);
        set_adb_status(ctx, "USB ADB: Phone not attached to driver - replug USB");
        return -1;
    }

    while (tries++ < 64) {
        int r = adb_recv_packet(ctx, &hdr, payload, ADB_RX_BUF_SIZE);
        if (r != 0) {
            ce_boot_log("ADB: Handshake recv failed");
            return -1;
        }

        if (hdr.command == ADB_CMD_CNXN) {
            ctx->maxdata = (hdr.arg1 > 0 && hdr.arg1 < ADB_MAXDATA) ? hdr.arg1 : ADB_MAXDATA;
            ctx->cnxn_ready = 1;
            ce_boot_log("ADB: CNXN authorized!");
            set_adb_status(ctx, "USB ADB: Authorized - Open ZCarlink+ USB mode");
            return 0;
        } else if (hdr.command == ADB_CMD_AUTH && hdr.arg0 == ADB_AUTH_TOKEN && hdr.data_length == 20) {
            if (!sent_sig) {
                uint8_t sig[256];
                sent_sig = 1;
                ce_boot_log("ADB: Signing AUTH token with RSA-2048");
                adb_rsa_sign_token(payload, sig);
                if (adb_send_packet(ctx, ADB_CMD_AUTH, ADB_AUTH_SIGNATURE, 0, sig, 256) != 0) {
                    return -1;
                }
            } else if (!sent_pub) {
                sent_pub = 1;
                ce_boot_log("ADB: Sending RSAPUBLICKEY (User tap Allow on phone)");
                set_adb_status(ctx, "USB ADB: Tap 'Allow USB Debugging' on phone!");
                if (adb_send_packet(ctx, ADB_CMD_AUTH, ADB_AUTH_RSAPUBLICKEY, 0,
                                    (const uint8_t *)g_adb_rsa_pubkey_b64,
                                    (uint32_t)strlen(g_adb_rsa_pubkey_b64) + 1) != 0) {
                    return -1;
                }
            } else {
                /* 用户在手机端拒绝了 USB 调试授权 */
                return -1;
            }
        }
    }
    return -1;
}

/* 向手机 adbd 发起 OPEN "tcp:<port>\0" 建立有线投屏流 */
int adb_usb_open_tcp(ADB_USB_CTX *ctx, uint16_t port) {
    char dest[32];
    ADB_HEADER hdr;
    uint8_t *payload = ctx->rx_buf; /* 复用 16KB 接收缓冲，避免 4KB 栈占用 */
    int tries = 0;

    if (!ctx || !ctx->cnxn_ready || ctx->h_dev == INVALID_HANDLE_VALUE) return -1;

    ctx->local_id++;
    if (ctx->local_id == 0 || ctx->local_id >= 900U) ctx->local_id = 1;
    ctx->remote_id   = 0;
    ctx->stream_open = 0;
    ctx->rx_head     = 0;
    ctx->rx_tail     = 0;

    sprintf(dest, "tcp:%u", (unsigned int)port);
    if (adb_send_packet(ctx, ADB_CMD_OPEN, ctx->local_id, 0,
                        (const uint8_t *)dest, (uint32_t)strlen(dest) + 1) != 0) {
        ctx->cnxn_ready = 0;
        return -1;
    }

    while (tries++ < 8) {
        int r = adb_recv_packet(ctx, &hdr, payload, ADB_RX_BUF_SIZE);
        if (r != 0) {
            ctx->cnxn_ready = 0;
            return -1;
        }
        if (hdr.command == ADB_CMD_OKAY && hdr.arg1 == ctx->local_id) {
            ctx->remote_id   = hdr.arg0;
            ctx->stream_open = 1;
            InterlockedExchange(&ctx->tx_ready, 1);
            ce_boot_log("ADB: OPEN tcp tunnel OKAY!");
            set_adb_status(ctx, "USB ADB: Tunnel Ready - Waiting for Stream");
            return 1;
        } else if (hdr.command == ADB_CMD_CLSE && hdr.arg1 == ctx->local_id) {
            /* 手机端 ZCarlink+ 尚未开启 USB 监听，返回 0 稍后重试 OPEN (保持 CNXN) */
            set_adb_status(ctx, "USB ADB Ready - Tap 'USB ADB' in ZCarlink+ on phone");
            return 0;
        } else if (hdr.command == ADB_CMD_CLSE) {
            /* 忽略旧流残留 CLSE */
            continue;
        }
    }
    return 0;
}

int adb_usb_stream_send(ADB_USB_CTX *ctx, const uint8_t *buf, uint32_t len) {
    uint32_t sent = 0;
    uint32_t max_chunk;

    if (!ctx || !ctx->stream_open || ctx->h_dev == INVALID_HANDLE_VALUE) return -1;

    /* 避开 512 字节整倍数，杜绝 WinCE adb_driver.dll (无 ZLP) 挂起 */
    max_chunk = (ctx->maxdata > 4000U) ? 4000U : ctx->maxdata;
    if (max_chunk > 512U && (max_chunk % 512U) == 0) max_chunk -= 4U;

    /* 严格串行化 WRTE 帧与 Android adbd 的 1-in-flight OKAY 流控，杜绝并发双 WRTE 触发 CLSE */
    EnterCriticalSection(&ctx->wrte_lock);
    while (sent < len) {
        uint32_t chunk = len - sent;
        int wait_cnt = 0;
        if (chunk > max_chunk) chunk = max_chunk;
        if (chunk >= 512U && (chunk % 512U) == 0) chunk -= 1U;

        while (InterlockedExchange(&ctx->tx_ready, 0) == 0) {
            if (!ctx->stream_open) {
                LeaveCriticalSection(&ctx->wrte_lock);
                return -1;
            }
            if (++wait_cnt > 200) {
                /* 对端 400ms 未回 OKAY，绝不违规强发第二个 WRTE，安全放弃本次发送 */
                LeaveCriticalSection(&ctx->wrte_lock);
                return (int)sent;
            }
            Sleep(1);
        }

        if (adb_send_packet(ctx, ADB_CMD_WRTE, ctx->local_id, ctx->remote_id,
                            buf + sent, chunk) != 0) {
            ctx->stream_open = 0;
            ctx->cnxn_ready  = 0;
            LeaveCriticalSection(&ctx->wrte_lock);
            return -1;
        }
        sent += chunk;
    }
    LeaveCriticalSection(&ctx->wrte_lock);
    return (int)sent;
}

int adb_usb_shell_exec(ADB_USB_CTX *ctx, const char *cmd) {
    char dest[540];
    uint32_t sid;
    size_t clen, total;
    if (!ctx || !ctx->cnxn_ready || ctx->h_dev == INVALID_HANDLE_VALUE || !cmd || !cmd[0]) return -1;
    clen = strlen(cmd);
    if (clen > 520) clen = 520;
    memcpy(dest, "shell:", 6);
    memcpy(dest + 6, cmd, clen);
    total = 6 + clen + 1;
    /* 规避 512 字节整倍数，杜绝无 ZLP 的 WinCE adb_driver.dll 挂起 */
    if ((total % 512U) == 0) {
        dest[6 + clen] = ' ';
        clen++;
        total++;
    }
    dest[6 + clen] = '\0';
    sid = ctx->shell_next_id++;
    if (ctx->shell_next_id < 1000U || ctx->shell_next_id > 60000U) ctx->shell_next_id = 1000U;
    return adb_send_packet(ctx, ADB_CMD_OPEN, sid, 0,
                           (const uint8_t *)dest, (uint32_t)total);
}

int adb_usb_stream_recv(ADB_USB_CTX *ctx, uint8_t *buf, uint32_t max_len) {
    if (!ctx || !ctx->stream_open || ctx->h_dev == INVALID_HANDLE_VALUE) return -1;

    while (ctx->rx_head >= ctx->rx_tail) {
        ADB_HEADER hdr;
        int r;
        ctx->rx_head = 0;
        ctx->rx_tail = 0;

        r = adb_recv_packet(ctx, &hdr, ctx->rx_buf, ADB_RX_BUF_SIZE);
        if (r != 0) {
            ctx->stream_open = 0;
            ctx->cnxn_ready  = 0;
            return -1;
        }

        /* 免 Root 并发 ADB shell 子流 (local_id >= 1000): 静默应答 OKAY/CLSE，绝不阻塞视频主通道 */
        if (hdr.arg1 >= 1000U) {
            if (hdr.command == ADB_CMD_WRTE) {
                adb_send_packet(ctx, ADB_CMD_OKAY, hdr.arg1, hdr.arg0, NULL, 0);
                if (hdr.data_length > 0 && hdr.data_length < ADB_RX_BUF_SIZE) {
                    ctx->rx_buf[hdr.data_length] = '\0';
                    if (strstr((const char *)ctx->rx_buf, "Error") ||
                        strstr((const char *)ctx->rx_buf, "Exception") ||
                        strstr((const char *)ctx->rx_buf, "Starting")) {
                        char m[240];
                        size_t n = hdr.data_length < 210 ? hdr.data_length : 210;
                        ctx->rx_buf[n] = '\0';
                        sprintf(m, "ADB-SHELL: %s", (const char *)ctx->rx_buf);
                        ce_boot_log(m);
                    }
                }
            } else if (hdr.command == ADB_CMD_CLSE) {
                adb_send_packet(ctx, ADB_CMD_CLSE, hdr.arg1, hdr.arg0, NULL, 0);
            }
            continue;
        }

        if (hdr.command == ADB_CMD_WRTE && hdr.arg0 == ctx->remote_id && hdr.arg1 == ctx->local_id) {
            ctx->rx_tail = hdr.data_length;
            /* 立即回复 OKAY 让手机端 adbd 全速连续推送下一包 */
            if (adb_send_packet(ctx, ADB_CMD_OKAY, ctx->local_id, ctx->remote_id, NULL, 0) != 0) {
                ctx->stream_open = 0;
                ctx->cnxn_ready  = 0;
                return -1;
            }
            if (ctx->rx_tail > 0) break;
        } else if (hdr.command == ADB_CMD_OKAY && hdr.arg0 == ctx->remote_id && hdr.arg1 == ctx->local_id) {
            InterlockedExchange(&ctx->tx_ready, 1);
        } else if (hdr.command == ADB_CMD_CLSE && hdr.arg1 == ctx->local_id) {
            adb_send_packet(ctx, ADB_CMD_CLSE, ctx->local_id, ctx->remote_id, NULL, 0);
            ctx->stream_open = 0;
            return -1;
        }
    }

    {
        uint32_t avail = ctx->rx_tail - ctx->rx_head;
        uint32_t take  = (avail < max_len) ? avail : max_len;
        memcpy(buf, ctx->rx_buf + ctx->rx_head, take);
        ctx->rx_head += take;
        if (ctx->rx_head == ctx->rx_tail) {
            ctx->rx_head = 0;
            ctx->rx_tail = 0;
        }
        return (int)take;
    }
}

#endif /* !ADB_UNIT_TEST */
