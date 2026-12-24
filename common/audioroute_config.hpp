// Shared between the Tesla overlay and the background sysmodule.
// The overlay writes the config file, the sysmodule polls it and enforces it.
#pragma once

#include <switch.h>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <cstdarg>
#include <cctype>
#include <cstdlib>

namespace ar {

    // Program ID of the background sysmodule (atmosphere/contents/<id>/).
    constexpr u64 SysmoduleProgramId = 0x420000000000A0D1ULL;

    constexpr const char *ConfigDir = "sdmc:/config/audioroute";
    constexpr const char *ConfigPath = "sdmc:/config/audioroute/config.ini";
    constexpr const char *LogPath = "sdmc:/config/audioroute/log.txt";
    constexpr const char *LogOldPath = "sdmc:/config/audioroute/log.old.txt";
    constexpr long LogMaxSize = 128 * 1024; // rotate to log.old.txt past this

    // What to force the output to. "System" = don't touch, let HOS decide.
    // Applied with SetOutputTarget (audctl cmd 15), which overrides the headphone jack
    // and survives plugging/unplugging. Bluetooth isn't offered: forcing value 5 gave
    // only a low hiss on HOS 23.6.0. Instead the sysmodule steps aside while Bluetooth
    // audio is connected. USB is only ever forced while audio holds a USB audio streaming
    // interface (usbAudioStreamingAcquired): forcing it without one froze the console
    // (at boot with nothing attached, and with a UAC2 device HOS doesn't accept). With the
    // device unplugged a USB rule does nothing, like System, and applies again when it is
    // back. Firmware below 13.0.0 falls back to SetDefaultTarget, where only Speaker and Tv
    // work (and USB acts like System).
    // Bluetooth is never forced with SetOutputTarget either (that breaks Bluetooth audio
    // until reboot on 23.6.0): the rule releases any override, like System, and then asks
    // HOS to connect the paired Bluetooth audio device (btm:sys ConnectAudioDevice).
    enum class Route : u8 {
        System = 0,
        Speaker,
        Headphone,
        Tv,
        Usb,
        Bluetooth,
        Count
    };

    inline const char *routeName(Route r) {
        switch (r) {
            case Route::System: return "System";
            case Route::Speaker: return "Speakers";
            case Route::Headphone: return "Headphones";
            case Route::Tv: return "TV / HDMI";
            case Route::Usb: return "USB audio";
            case Route::Bluetooth: return "Bluetooth";
            default: return "?";
        }
    }

    inline const char *routeKey(Route r) {
        switch (r) {
            case Route::Speaker: return "speaker";
            case Route::Headphone: return "headphone";
            case Route::Tv: return "tv";
            case Route::Usb: return "usb";
            case Route::Bluetooth: return "bluetooth";
            default: return "system";
        }
    }

    inline Route routeFromKey(const char *s) {
        for (u8 i = 0; i < u8(Route::Count); i++) {
            if (std::strcmp(s, routeKey(Route(i))) == 0) {
                return Route(i);
            }
        }
        return Route::System;
    }

    // USB is skipped unless a USB audio device is in use by audio right now,
    // Bluetooth also gets skipped, unless a Bluetooth audio device is paired.
    inline Route nextRoute(Route r, bool bluetoothAvailable = true, bool usbAvailable = true) {
        Route n = r;
        do {
            n = Route((u8(n) + 1) % u8(Route::Count));
        } while ((n == Route::Usb && !usbAvailable) || (n == Route::Bluetooth && !bluetoothAvailable));
        return n;
    }

    inline AudioTarget toTarget(Route r) {
        switch (r) {
            case Route::Speaker: return AudioTarget_Speaker;
            case Route::Headphone: return AudioTarget_Headphone;
            case Route::Tv: return AudioTarget_Tv;
            case Route::Usb: return AudioTarget_UsbOutputDevice;
            default: return AudioTarget_Invalid;
        }
    }

    inline const char *targetName(AudioTarget t) {
        switch (t) {
            case AudioTarget_Speaker: return "Speakers";
            case AudioTarget_Headphone: return "Headphones";
            case AudioTarget_Tv: return "TV / HDMI";
            case AudioTarget_UsbOutputDevice: return "USB audio";
            case AudioTarget_Bluetooth: return "Bluetooth";
            default: return "Unknown";
        }
    }

    // Name plus raw number, for values read back from cmd 10100 (Bluetooth and
    // "automatic" have shown up as numbers outside 1-5).
    inline const char *outputName(s32 v, char *buf, size_t n) {
        if (v >= AudioTarget_Speaker && v <= AudioTarget_Bluetooth) {
            std::snprintf(buf, n, "%s(%d)", targetName(AudioTarget(v)), (int)v);
        } else {
            std::snprintf(buf, n, "?(%d)", (int)v);
        }
        return buf;
    }

    constexpr s32 StatusOutputBluetooth = 6; // cmd 10100 OutputTarget value seen for BT

    struct Config {
        Route docked = Route::System;
        Route handheld = Route::System;
        bool log = false; // debug log to LogPath
        bool unmuteAtBoot = false; // sysmodule clears all target mutes when it starts
    };

    // Caller must have sdmc mounted.
    inline Config loadConfig() {
        Config cfg;
        FILE *f = std::fopen(ConfigPath, "r");
        if (!f) { return cfg; }

        char line[96];
        while (std::fgets(line, sizeof(line), f)) {
            char key[32] = {}, val[32] = {};
            if (std::sscanf(line, " %31[^= ] = %31s", key, val) != 2) { continue; }
            if (std::strcmp(key, "docked") == 0) { cfg.docked = routeFromKey(val); }
            if (std::strcmp(key, "handheld") == 0) { cfg.handheld = routeFromKey(val); }
            if (std::strcmp(key, "log") == 0) { cfg.log = (val[0] == '1'); }
            if (std::strcmp(key, "unmute_at_boot") == 0) { cfg.unmuteAtBoot = (val[0] == '1'); }
        }
        std::fclose(f);
        return cfg;
    }

    // Caller must have sdmc mounted.
    inline bool saveConfig(const Config &cfg) {
        mkdir("sdmc:/config", 0777);
        mkdir(ConfigDir, 0777);
        FILE *f = std::fopen(ConfigPath, "w");
        if (!f) { return false; }
        std::fprintf(f, "docked=%s\nhandheld=%s\nlog=%d\nunmute_at_boot=%d\n",
                     routeKey(cfg.docked), routeKey(cfg.handheld), cfg.log ? 1 : 0,
                     cfg.unmuteAtBoot ? 1 : 0);
        std::fclose(f);
        return true;
    }

    inline bool isDocked() {
        ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
        if (R_FAILED(apmGetPerformanceMode(&mode))) { return false; }
        return mode == ApmPerformanceMode_Boost;
    }

    // Append one line to the debug log. Both processes call this, each opening and
    // closing the file per line, so their lines interleave instead of clobbering.
    // Timestamp = seconds since boot (sysmodules have no clock service set up).
    // Caller must have sdmc mounted.
    [[gnu::format(printf, 2, 3)]]
    inline void writeLog(const char *who, const char *fmt, ...) {
        struct stat st;
        if (stat(LogPath, &st) == 0 && st.st_size > LogMaxSize) {
            remove(LogOldPath);
            rename(LogPath, LogOldPath);
        }
        mkdir("sdmc:/config", 0777);
        mkdir(ConfigDir, 0777);

        FILE *f = std::fopen(LogPath, "a");
        if (!f) { return; }
        const u64 ms = armTicksToNs(armGetSystemTick()) / 1'000'000ULL;
        std::fprintf(f, "[%6llu.%03llu] %-3s ", (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000), who);
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(f, fmt, ap);
        va_end(ap);
        std::fputc('\n', f);
        std::fclose(f);
    }

    // audio status: the output actually in effect (incl. SetOutputTarget)
    // 20.0.0+ (checked on 23.6.0): cmd 10100 fills one struct (0x400-byte type-6 buffer;
    // am's play report "app_audio": FUN_7100072948 / FUN_7100071838). Its OutputTarget is
    // kept by audio itself and follows SetOutputTarget (cmd 15); Bluetooth reads back as 6.
    //
    // 14.0.0-19.x (checked on audio 16.1.0, 18.1.0 and 19.0.1; 13.2.1 has the same play
    // report object, read with cmd 21 instead of 10103): the play report data comes from
    // separate commands (10100 = 9 bytes of volumes, 10103 output target, 10104 channels,
    // 10106 default target), but the output target there is only what a client last told
    // audio with cmd 10000 NotifyAudioOutputTargetForPlayReport (plus "5" from the
    // unsupported-USB paths). Nothing inside audio writes it when cmd 15 switches the
    // output, so it can't confirm an override and isn't used. See forceWithoutReadback().
    struct AudioStatus {
        s8 speakerVolume;
        u8 speakerMute;
        s8 headphoneVolume;
        u8 headphoneMute;
        s8 usbVolume;
        u8 usbMute;
        s8 btVolume;
        u8 btMute;
        u8 headphonePowerLimited;
        u8 pad[3];
        s32 outputTarget;        // AudioTarget, but Bluetooth reads back as 6
        s32 defaultOutputTarget; // AudioTarget
        s32 outputChannelCount;
    };
    static_assert(sizeof(AudioStatus) == 0x18);

    inline Result getAudioStatus(AudioStatus *out) {
        if (hosversionBefore(20, 0, 0)) {
            return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
        }
        alignas(0x10) u8 buf[0x400] = {};
        const Result rc = serviceDispatch(audctlGetServiceSession(), 10100,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
            .buffers = { { buf, sizeof(buf) } },
        );
        if (R_SUCCEEDED(rc)) { std::memcpy(out, buf, sizeof(*out)); }
        return rc;
    }

    // 13.0.0-19.x: cmd 15 SetOutputTarget is the same as on 23.6.0 there (audio 13.2.1,
    // 16.1.0, 18.1.0 0x71000236dc, 19.0.1: values 0-5, 0x6ac above), but there's no
    // readback (13.x: cmd 21 GetAudioOutputTargetForPlayReport, also only what cmd 10000
    // was told), so it is applied "blind": on rule changes, dock changes and Bluetooth
    // disconnects, remembering what was set instead of reading it back. Before 13.0.0
    // nothing is checked, so only SetDefaultTarget is used there.
    inline bool forceWithoutReadback() {
        return hosversionAtLeast(13, 0, 0) && hosversionBefore(20, 0, 0);
    }

    // SetOutputTarget is usable (with or without readback).
    inline bool canSetOutputTarget() {
        return hosversionAtLeast(13, 0, 0);
    }

    // audctl cmd 40: GetSystemInformationForDebug
    // From the audio sysmodule (23.6.0): u32 category in, fixed 0x2000-byte out buffer
    // (Out | HipcMapAlias | FixedSize). Category 0 is the only one that writes anything:
    // a text dump of Bluetooth audio state (bluetoothNativeVolume,
    // isBluetoothNativeVolumeControlSupported, bluetoothAudioDeviceConnectionSequenceType,
    // then Name / Address / Sink- or SourceVolume per device).
    constexpr size_t DebugInfoSize = 0x2000;

    inline Result getBluetoothDebugInfo(char *out, size_t size) {
        if (size < DebugInfoSize) { return MAKERESULT(Module_Libnx, LibnxError_BadInput); }
        std::memset(out, 0, size);
        const u32 category = 0;
        return serviceDispatchIn(audctlGetServiceSession(), 40, category,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_FixedSize | SfBufferAttr_Out },
            .buffers = { { out, DebugInfoSize } },
        );
    }

    // Writes each line of the cmd 40 text to the log with a prefix.
    inline void logBluetoothDebugInfo(const char *who) {
        static char buf[DebugInfoSize];
        const Result rc = getBluetoothDebugInfo(buf, sizeof(buf));
        if (R_FAILED(rc)) { writeLog(who, "    bt debug info: rc=0x%x", rc); return; }
        buf[sizeof(buf) - 1] = 0;
        char *line = buf;
        while (line && *line) {
            char *nl = std::strchr(line, '\n');
            if (nl) { *nl = 0; }
            if (*line) { writeLog(who, "    bt: %s", line); }
            line = nl ? nl + 1 : nullptr;
        }
    }

    // Bluetooth audio devices (btm:sys)
    // Device address from audctl cmd 40's Bluetooth report (audio keeps it after a
    // disconnect): the first non-zero "xx-xx-xx-xx-xx-xx" or "xx:xx:..." in the text.
    inline bool parseBtAddress(BtdrvAddress *out) {
        static char buf[DebugInfoSize];
        if (R_FAILED(getBluetoothDebugInfo(buf, sizeof(buf)))) { return false; }
        buf[sizeof(buf) - 1] = 0;
        unsigned b[6];
        for (const char *p = buf; *p; p++) {
            if (!std::isxdigit((unsigned char)p[0]) || !std::isxdigit((unsigned char)p[1])) { continue; }
            const char sep = p[2];
            if (sep != '-' && sep != ':') { continue; }
            bool ok = true;
            for (int i = 0; i < 6 && ok; i++) {
                const char *q = p + i * 3;
                ok = std::isxdigit((unsigned char)q[0]) && std::isxdigit((unsigned char)q[1]) && (i == 5 || q[2] == sep);
                if (ok) { const char hex[3] = { q[0], q[1], 0 }; b[i] = unsigned(std::strtoul(hex, nullptr, 16)); }
            }
            if (ok && (b[0] | b[1] | b[2] | b[3] | b[4] | b[5])) {
                for (int i = 0; i < 6; i++) { out->address[i] = u8(b[i]); }
                return true;
            }
        }
        return false;
    }

    // Number of paired Bluetooth audio devices (0 if btm:sys isn't reachable).
    inline s32 pairedBtAudioDevices(BtmAudioDevice *first = nullptr) {
        if (R_FAILED(btmsysInitialize())) { return 0; }
        BtmAudioDevice devs[8] = {};
        s32 n = 0;
        if (R_FAILED(btmsysGetPairedAudioDevices(devs, 8, &n))) n = 0;
        if (n > 0 && first) { *first = devs[0]; }
        btmsysExit();
        return n;
    }

    // Device to connect: the one audio last reported (it keeps the address after a
    // disconnect), else the first paired audio device.
    inline bool findBtDevice(BtdrvAddress *out) {
        if (parseBtAddress(out)) { return true; }
        BtmAudioDevice d;
        if (pairedBtAudioDevices(&d) > 0) { *out = d.addr; return true; }
        return false;
    }

    // Asks HOS to connect; returns at once (HOS pages the device in the background).
    inline Result connectBtDevice(const BtdrvAddress &addr) {
        Result rc = btmsysInitialize();
        if (R_FAILED(rc)) { return rc; }
        rc = btmsysConnectAudioDevice(addr);
        btmsysExit();
        return rc;
    }

    // USB (usb:hs, read-only queries)
    // HOS switches to a USB audio device by itself once audio's USB driver has accepted it.
    // Forcing SetOutputTarget(4) without that leaves audio waiting on a device it never
    // opened, and the console freezes. These only query interfaces: nothing is acquired,
    // so nothing is taken away from audio or hid.
    inline const char *usbClassName(u8 c) {
        switch (c) {
            case 0x00: return "per-interface";
            case 0x01: return "audio";
            case 0x03: return "HID";
            case 0x08: return "mass storage";
            case 0x09: return "hub";
            case 0xef: return "misc";
            case 0xfe: return "app-specific";
            case 0xff: return "vendor";
            default: return "other";
        }
    }

    inline const char *audioSubclassName(u8 s) {
        switch (s) {
            case 1: return "control";
            case 2: return "streaming";
            case 3: return "MIDI";
            default: return "?";
        }
    }

    // usb:hs "acquired" only lists interfaces the calling process holds, so an interface
    // audio holds shows up as: listed by QueryAllInterfaces, missing from
    // QueryAvailableInterfaces
    inline bool sameUsbInterface(const UsbHsInterface &a, const UsbHsInterface &b) {
        return a.busID == b.busID && a.deviceID == b.deviceID &&
               a.inf.interface_desc.bInterfaceNumber == b.inf.interface_desc.bInterfaceNumber;
    }

    // True when another process (audio) holds a USB audio streaming interface, i.e. a USB
    // audio output exists that SetOutputTarget(4) can use.
    inline bool usbAudioStreamingAcquired() {
        if (R_FAILED(usbHsInitialize())) { return false; }
        static UsbHsInterface all[16], avail[16];
        UsbHsInterfaceFilter none = {};
        s32 na = 0, nv = 0;
        bool found = false;
        if (R_SUCCEEDED(usbHsQueryAllInterfaces(&none, all, sizeof(all), &na)) &&
            R_SUCCEEDED(usbHsQueryAvailableInterfaces(&none, avail, sizeof(avail), &nv))) {
            for (s32 i = 0; i < na && i < 16 && !found; i++) {
                const auto &d = all[i].inf.interface_desc;
                if (d.bInterfaceClass != 1 || d.bInterfaceSubClass != 2) { continue; }
                bool free = false;
                for (s32 j = 0; j < nv && j < 16; j++) {
                    if (sameUsbInterface(all[i], avail[j])) free = true;
                }
                if (!free) { found = true; }
            }
        }
        usbHsExit();
        return found;
    }

    inline void logUsbInterfaces(const char *who, const char *what, UsbHsInterface *ifs, s32 n, s32 cap) {
        writeLog(who, "usb %s: %d interface(s)", what, n);
        for (s32 i = 0; i < n && i < cap; i++) {
            const UsbHsInterface &u = ifs[i];
            const auto &id = u.inf.interface_desc;
            const u8 cls = id.bInterfaceClass;
            writeLog(who, "  [%d] bus %u dev %u path %.64s  %04x:%04x usb %x.%02x",
                     u.inf.ID, u.busID, u.deviceID, u.pathstr, u.device_desc.idVendor,
                     u.device_desc.idProduct, u.device_desc.bcdUSB >> 8, u.device_desc.bcdUSB & 0xff);
            writeLog(who, "      if %u alt %u: class %02x (%s%s%s) sub %02x proto %02x, %u endpoint(s)",
                     id.bInterfaceNumber, id.bAlternateSetting, cls, usbClassName(cls),
                     cls == 1 ? " " : "", cls == 1 ? audioSubclassName(id.bInterfaceSubClass) : "",
                     id.bInterfaceSubClass, id.bInterfaceProtocol, id.bNumEndpoints);
            for (int e = 0; e < 15; e++) {
                const auto &in = u.inf.input_endpoint_descs[e];
                const auto &out = u.inf.output_endpoint_descs[e];
                if (in.bLength) {
                    writeLog(who, "      ep %02x in  attr %02x maxpkt %u interval %u", in.bEndpointAddress,
                             in.bmAttributes, in.wMaxPacketSize, in.bInterval);
                }
                if (out.bLength) {
                    writeLog(who, "      ep %02x out attr %02x maxpkt %u interval %u", out.bEndpointAddress,
                             out.bmAttributes, out.wMaxPacketSize, out.bInterval);
                }
            }
        }
    }

    // Logs every USB interface HOS knows and which are still available; the ones missing from
    // "available" are held by another process (audio, hid).
    inline void logUsbInfo(const char *who) {
        Result rc = usbHsInitialize();
        if (R_FAILED(rc)) { writeLog(who, "usb: usbHsInitialize rc=0x%x", rc); return; }
        static UsbHsInterface ifs[16];
        UsbHsInterfaceFilter all = {};  // Flags 0: no filtering
        s32 n = 0;
        rc = usbHsQueryAllInterfaces(&all, ifs, sizeof(ifs), &n);
        if (R_FAILED(rc)) { writeLog(who, "usb all: rc=0x%x", rc); }
        else { logUsbInterfaces(who, "all", ifs, n, 16); }
        n = 0;
        rc = usbHsQueryAvailableInterfaces(&all, ifs, sizeof(ifs), &n);
        if (R_FAILED(rc)) { writeLog(who, "usb available: rc=0x%x", rc); }
        else { logUsbInterfaces(who, "available (not held by any process)", ifs, n, 16); }
        usbHsExit();
        // Interfaces missing from "available" are held by another process (audio, hid).
        writeLog(who, "usb: USB audio streaming interface held by audio: %s",
                 usbAudioStreamingAcquired() ? "yes" : "no");
        AudioTarget act = AudioTarget_Invalid;
        if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&act); }
        writeLog(who, "usb: HOS active output is %s", targetName(act));
    }

}
