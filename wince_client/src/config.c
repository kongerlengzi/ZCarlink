#include "config.h"

/*
 * WinCE 6.0 没有 GetPrivateProfileString API，
 * 因此采用零堆分配的轻量 INI 解析器直接读取 UTF-8/ASCII 配置文件。
 */

void ce_config_set_defaults(CE_CONFIG *cfg) {
    int sw, sh;
    CE_MEM_INFO mi;
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    sw = GetSystemMetrics(SM_CXSCREEN);
    sh = GetSystemMetrics(SM_CYSCREEN);
    ce_get_mem_info(&mi);
    cfg->width          = (sw >= 320 && sw <= CE_MAX_SCREEN_W) ? sw : CE_DEFAULT_SCREEN_W;
    cfg->height         = (sh >= 240 && sh <= CE_MAX_SCREEN_H) ? sh : CE_DEFAULT_SCREEN_H;
    cfg->auto_adapt     = 1;
#ifdef ZCARLINK_NO_WIFI
    /* USB 精简版默认关闭 COM/DMO/DShow 探测 (避免 ole32/quartz/ddraw 等 DLL 造成数 MB 峰值)；
     * zcarlink.ini 显式设置 HwDecode=1 仍可开启 */
    cfg->enable_hw_decode = 0;
#else
    cfg->enable_hw_decode = 1;
#endif
    /* 根据车机实际物理内存自动选择最佳起始帧率与缓冲上限 */
    cfg->max_fps        = (mi.total_phys_kb > 0 && mi.total_phys_kb < 72000) ? 24 : 30;
    cfg->fullscreen     = 1;
    cfg->touch_offset_x = 0;
    cfg->touch_offset_y = 0;

    cfg->video_buffer_kb = (mi.total_phys_kb > 0 && mi.total_phys_kb < 72000) ? 256 : CE_DEFAULT_VIDEO_BUF_KB;
    cfg->audio_buffers   = 4;
    cfg->use_rgb565      = 1;

    cfg->preferred_mode     = CE_PREF_AUTO;
    cfg->wifi_port          = 52888;
    cfg->discovery_port     = 52889;
    cfg->carlife_ctrl_port  = 7240;
    cfg->carlife_video_port = 8240;
    cfg->carlife_audio_port = 9240;
    cfg->carlife_touch_port = 9340;
    strncpy(cfg->usb_device, "ADB1:", sizeof(cfg->usb_device) - 1);
    cfg->usb_baud_rate     = 921600;
    cfg->bt_rfcomm_channel = 12;
    strncpy(cfg->device_name, "ZCarlink-WinCE6", sizeof(cfg->device_name) - 1);
    cfg->disable_foreign_adb = 1;
    cfg->language = 0; /* 默认中文 */

    cfg->enable_cebridge = 1;
    cfg->enable_carlife  = 1;
    cfg->enable_iccoa    = 1;
    cfg->iccoa_mode      = 0;

    /* 默认关闭 WinCE 本地 waveOut 占用，避免与原车蓝牙 A2DP 抢占声卡导致蓝牙断连闪屏 */
    cfg->enable_audio    = 0;
    cfg->sample_rate     = 44100;
    cfg->channels        = 2;
    cfg->bits_per_sample = 16;
}

static char *trim_whitespace(char *s) {
    char *end;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (*s == '\0') return s;
    end = s + strlen(s) - 1;
    while (end > s && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
        *end = '\0';
        end--;
    }
    return s;
}

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static void apply_kv(CE_CONFIG *cfg, const char *section, const char *key, const char *val) {
    if (str_ieq(section, "Display")) {
        if (str_ieq(key, "Width")) cfg->width = atoi(val);
        else if (str_ieq(key, "Height")) cfg->height = atoi(val);
        else if (str_ieq(key, "MaxFPS")) cfg->max_fps = atoi(val);
        else if (str_ieq(key, "Fullscreen")) cfg->fullscreen = atoi(val);
        else if (str_ieq(key, "AutoAdapt")) cfg->auto_adapt = atoi(val);
        else if (str_ieq(key, "HwDecode")) cfg->enable_hw_decode = atoi(val);
        else if (str_ieq(key, "TouchOffsetX")) cfg->touch_offset_x = atoi(val);
        else if (str_ieq(key, "TouchOffsetY")) cfg->touch_offset_y = atoi(val);
        else if (str_ieq(key, "Language")) {
            cfg->language = (str_ieq(val, "en") || str_ieq(val, "english")) ? 1 : 0;
        }
    } else if (str_ieq(section, "Memory")) {
        if (str_ieq(key, "VideoBufferKB")) cfg->video_buffer_kb = atoi(val);
        else if (str_ieq(key, "AudioBuffers")) cfg->audio_buffers = atoi(val);
        else if (str_ieq(key, "UseRGB565")) cfg->use_rgb565 = atoi(val);
    } else if (str_ieq(section, "Transport")) {
        if (str_ieq(key, "PreferredMode")) {
            if (str_ieq(val, "wifi")) cfg->preferred_mode = CE_PREF_WIFI;
            else if (str_ieq(val, "usb")) cfg->preferred_mode = CE_PREF_USB;
            else if (str_ieq(val, "bluetooth") || str_ieq(val, "bt")) cfg->preferred_mode = CE_PREF_BT;
            else cfg->preferred_mode = CE_PREF_AUTO;
        } else if (str_ieq(key, "WifiPort")) cfg->wifi_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "DiscoveryPort")) cfg->discovery_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "CarLifeCtrlPort")) cfg->carlife_ctrl_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "CarLifeVideoPort")) cfg->carlife_video_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "CarLifeAudioPort")) cfg->carlife_audio_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "CarLifeTouchPort")) cfg->carlife_touch_port = (uint16_t)atoi(val);
        else if (str_ieq(key, "UsbDevice")) {
            memset(cfg->usb_device, 0, sizeof(cfg->usb_device));
            strncpy(cfg->usb_device, val, sizeof(cfg->usb_device) - 1);
        } else if (str_ieq(key, "UsbBaudRate")) cfg->usb_baud_rate = (uint32_t)atol(val);
        else if (str_ieq(key, "BtRfcommChannel")) cfg->bt_rfcomm_channel = (uint8_t)atoi(val);
        else if (str_ieq(key, "DisableOtherAdbDrivers")) cfg->disable_foreign_adb = atoi(val);
        else if (str_ieq(key, "DeviceName")) {
            memset(cfg->device_name, 0, sizeof(cfg->device_name));
            strncpy(cfg->device_name, val, sizeof(cfg->device_name) - 1);
        }
    } else if (str_ieq(section, "Protocol")) {
        if (str_ieq(key, "EnableCEBridge")) cfg->enable_cebridge = atoi(val);
        else if (str_ieq(key, "EnableCarLife")) cfg->enable_carlife = atoi(val);
        else if (str_ieq(key, "EnableICCOA")) cfg->enable_iccoa = atoi(val);
        else if (str_ieq(key, "IccoaMode")) cfg->iccoa_mode = atoi(val);
    } else if (str_ieq(section, "Audio")) {
        if (str_ieq(key, "EnableAudio")) cfg->enable_audio = atoi(val);
        else if (str_ieq(key, "SampleRate")) cfg->sample_rate = (uint32_t)atol(val);
        else if (str_ieq(key, "Channels")) cfg->channels = (uint16_t)atoi(val);
        else if (str_ieq(key, "BitsPerSample")) cfg->bits_per_sample = (uint16_t)atoi(val);
    }
}

int ce_config_load_from_file(CE_CONFIG *cfg, const WCHAR *ini_path) {
    HANDLE hf;
    char buf[8192];
    DWORD read_bytes = 0;
    char section[32];
    char *p, *line, *eq, *k, *v;

    if (!cfg || !ini_path) return -1;
    ce_config_set_defaults(cfg);

    hf = CreateFileW(ini_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return -1;
    }

    if (!ReadFile(hf, buf, sizeof(buf) - 1, &read_bytes, NULL) || read_bytes == 0) {
        CloseHandle(hf);
        return -1;
    }
    CloseHandle(hf);
    buf[read_bytes] = '\0';

    /* 跳过 UTF-8 BOM */
    p = buf;
    if (read_bytes >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) {
        p += 3;
    }

    section[0] = '\0';
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        line = trim_whitespace(p);

        if (line[0] != '\0' && line[0] != ';' && line[0] != '#') {
            if (line[0] == '[') {
                char *rb = strchr(line, ']');
                if (rb) {
                    *rb = '\0';
                    memset(section, 0, sizeof(section));
                    strncpy(section, trim_whitespace(line + 1), sizeof(section) - 1);
                }
            } else {
                eq = strchr(line, '=');
                if (eq) {
                    *eq = '\0';
                    k = trim_whitespace(line);
                    v = trim_whitespace(eq + 1);
                    apply_kv(cfg, section, k, v);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    /* 自适应车机物理屏幕分辨率 (AutoAdapt=1 时换到不同分辨率车机也自动点对点匹配) */
    {
        int hw_w = GetSystemMetrics(SM_CXSCREEN);
        int hw_h = GetSystemMetrics(SM_CYSCREEN);
        if (cfg->auto_adapt && hw_w >= 320 && hw_w <= CE_MAX_SCREEN_W &&
            hw_h >= 240 && hw_h <= CE_MAX_SCREEN_H) {
            cfg->width  = hw_w;
            cfg->height = hw_h;
        }
        if (cfg->width <= 0)  cfg->width  = hw_w;
        if (cfg->height <= 0) cfg->height = hw_h;
    }
    if (cfg->width > CE_MAX_SCREEN_W)  cfg->width  = CE_MAX_SCREEN_W;
    if (cfg->height > CE_MAX_SCREEN_H) cfg->height = CE_MAX_SCREEN_H;
    if (cfg->max_fps < 15) cfg->max_fps = 20;
    if (cfg->max_fps > 60) cfg->max_fps = 60;
    if (cfg->video_buffer_kb < 128)  cfg->video_buffer_kb = 128;
    if (cfg->video_buffer_kb > 1024) cfg->video_buffer_kb = 1024;
    if (cfg->audio_buffers < 2) cfg->audio_buffers = 2;
    if (cfg->audio_buffers > CE_MAX_AUDIO_BUFFERS) cfg->audio_buffers = CE_MAX_AUDIO_BUFFERS;

    return 0;
}

int ce_config_save_to_file(const CE_CONFIG *cfg, const WCHAR *ini_path) {
    HANDLE hf;
    char out[2048];
    DWORD written = 0;
    const char *pref_str = "auto";

    if (!cfg || !ini_path) return -1;
    if (cfg->preferred_mode == CE_PREF_WIFI) pref_str = "wifi";
    else if (cfg->preferred_mode == CE_PREF_USB) pref_str = "usb";
    else if (cfg->preferred_mode == CE_PREF_BT) pref_str = "bt";

    sprintf(out,
            "; ZCarlink WinCE 6.0 Config (Auto Saved)\r\n"
            "[Display]\r\n"
            "Width=%d\r\n"
            "Height=%d\r\n"
            "MaxFPS=%d\r\n"
            "Fullscreen=%d\r\n"
            "AutoAdapt=%d\r\n"
            "HwDecode=%d\r\n"
            "TouchOffsetX=%d\r\n"
            "TouchOffsetY=%d\r\n"
            "Language=%s\r\n"
            "\r\n"
            "[Memory]\r\n"
            "VideoBufferKB=%d\r\n"
            "AudioBuffers=%d\r\n"
            "UseRGB565=%d\r\n"
            "\r\n"
            "[Transport]\r\n"
            "PreferredMode=%s\r\n"
            "WifiPort=%u\r\n"
            "DiscoveryPort=%u\r\n"
            "CarLifeCtrlPort=%u\r\n"
            "CarLifeVideoPort=%u\r\n"
            "CarLifeAudioPort=%u\r\n"
            "CarLifeTouchPort=%u\r\n"
            "UsbDevice=%s\r\n"
            "UsbBaudRate=%lu\r\n"
            "BtRfcommChannel=%u\r\n"
            "DeviceName=%s\r\n"
            "DisableOtherAdbDrivers=%d\r\n"
            "\r\n"
            "[Protocol]\r\n"
            "EnableCEBridge=%d\r\n"
            "EnableCarLife=%d\r\n"
            "EnableICCOA=%d\r\n"
            "IccoaMode=%d\r\n"
            "\r\n"
            "[Audio]\r\n"
            "EnableAudio=%d\r\n"
            "SampleRate=%lu\r\n"
            "Channels=%u\r\n"
            "BitsPerSample=%u\r\n",
            cfg->width, cfg->height, cfg->max_fps, cfg->fullscreen, cfg->auto_adapt,
            cfg->enable_hw_decode,
            cfg->touch_offset_x, cfg->touch_offset_y, cfg->language ? "en" : "zh",
            cfg->video_buffer_kb, cfg->audio_buffers, cfg->use_rgb565,
            pref_str, (unsigned int)cfg->wifi_port, (unsigned int)cfg->discovery_port,
            (unsigned int)cfg->carlife_ctrl_port, (unsigned int)cfg->carlife_video_port,
            (unsigned int)cfg->carlife_audio_port, (unsigned int)cfg->carlife_touch_port,
            cfg->usb_device, (unsigned long)cfg->usb_baud_rate,
            (unsigned int)cfg->bt_rfcomm_channel, cfg->device_name, cfg->disable_foreign_adb,
            cfg->enable_cebridge, cfg->enable_carlife, cfg->enable_iccoa, cfg->iccoa_mode,
            cfg->enable_audio, (unsigned long)cfg->sample_rate,
            (unsigned int)cfg->channels, (unsigned int)cfg->bits_per_sample);

    hf = CreateFileW(ini_path, GENERIC_WRITE, 0, NULL,
                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return -1;
    WriteFile(hf, out, (DWORD)strlen(out), &written, NULL);
    CloseHandle(hf);
    return (written > 0) ? 0 : -1;
}

void ce_config_get_exe_dir_ini(WCHAR *out_path, size_t max_chars) {
    DWORD len;
    WCHAR *slash;
    if (!out_path || max_chars < 32) return;
    len = GetModuleFileNameW(NULL, out_path, (DWORD)max_chars - 20);
    if (len == 0) {
        wcscpy(out_path, L"\\zcarlink.ini");
        return;
    }
    slash = wcsrchr(out_path, L'\\');
    if (slash) {
        wcscpy(slash + 1, L"zcarlink.ini");
    } else {
        wcscpy(out_path, L"zcarlink.ini");
    }
}
