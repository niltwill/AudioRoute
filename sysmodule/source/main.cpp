// AudioRoute background sysmodule.
//
// HOS resets the default audio target whenever the dock state changes (that's why
// switch_internal_speakers_nro says "redocking resets this setting"). This module
// polls the dock state and the config file, and re-applies the chosen target.
// With log=1 in config.ini it also records what HOS does with the targets.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <switch.h>

#include "audioroute_config.hpp"

#define INNER_HEAP_SIZE 0x20000

extern "C" {

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __libnx_initheap(void) {
    static u8 inner_heap[INNER_HEAP_SIZE];
    extern void *fake_heap_start;
    extern void *fake_heap_end;
    fake_heap_start = inner_heap;
    fake_heap_end = inner_heap + sizeof(inner_heap);
}

void __appInit(void) {
    Result rc = smInitialize();
    if (R_FAILED(rc)) { diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM)); }

    if (R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc)) { diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS)); }
    fsdevMountSdmc();

    // sm blocks until these are registered, so starting from boot2 is fine.
    rc = apmInitialize();
    if (R_FAILED(rc)) { diagAbortWithResult(rc); }
    rc = audctlInitialize();
    if (R_FAILED(rc)) { diagAbortWithResult(rc); }

    // sm stays open: the Bluetooth rule opens btm:sys on demand later (with sm closed
    // that failed with 0xe401, invalid handle).
}

void __appExit(void) {
    smExit();
    audctlExit();
    apmExit();
    fsdevUnmountAll();
    fsExit();
}

} // extern "C"

namespace {

    constexpr u64 TickNs = 250'000'000ULL;         // main loop period
    constexpr u64 ConfigPollNs = 1'000'000'000ULL; // re-read config.ini this often
    constexpr u64 SettleNs = 1'500'000'000ULL;     // let HOS finish its own switch after a dock change
    constexpr u64 ReapplyGapNs = 2'000'000'000ULL; // min gap between our own SetDefaultTarget calls
    constexpr u64 BootGraceNs = 45'000'000'000ULL; // no forcing before 45 s of uptime: a forced
                                                   // output right after boot froze the console

    u64 nowNs() { return armTicksToNs(armGetSystemTick()); }

    bool g_log = false;

    #define LOG(...) do { if (g_log) ar::writeLog("sys", __VA_ARGS__); } while (0)

    AudioTarget activeTarget() {
        AudioTarget t = AudioTarget_Invalid;
        if (hosversionAtLeast(13, 0, 0)) audctlGetActiveOutputTarget(&t);
        return t;
    }

    // One line per output: volume, mute, and (pre-18.0.0 only) connected state.
    void logSnapshot() {
        if (!g_log) return;
        constexpr AudioTarget targets[] = {
            AudioTarget_Speaker, AudioTarget_Headphone, AudioTarget_Tv, AudioTarget_UsbOutputDevice,
            AudioTarget_Bluetooth,
        };
        for (auto t : targets) {
            s32 vol = -1; bool mute = false, conn = false;
            const Result rv = audctlGetTargetVolume(&vol, t);
            const Result rm = audctlIsTargetMute(&mute, t);
            char connStr[16] = "n/a";
            if (hosversionBefore(18, 0, 0) && R_SUCCEEDED(audctlIsTargetConnected(&conn, t))) {
                std::snprintf(connStr, sizeof(connStr), "%s", conn ? "yes" : "no");
            }
            ar::writeLog("sys", "    %-10s vol=%d%s mute=%s connected=%s",
                         ar::targetName(t), vol, R_FAILED(rv) ? "(err)" : "",
                         R_FAILED(rm) ? "err" : (mute ? "yes" : "no"), connStr);
        }
    }

    // "Mute When Headphones Are Disconnected" (and docking) leave the Speaker target
    // muted. Asking for Speakers explicitly means wanting to hear them, so unmute once
    // when we force them. Later mutes (unplugging headphones again, Mute all) stay.
    void unmuteSpeakers() {
        bool muted = false;
        if (R_SUCCEEDED(audctlIsTargetMute(&muted, AudioTarget_Speaker)) && muted) {
            const Result rc = audctlSetTargetMute(AudioTarget_Speaker, false);
            LOG("speakers were muted, unmuting -> rc=0x%x", rc);
        }
    }

    void logConfig(const ar::Config &c) {
        LOG("config: docked=%s handheld=%s unmute_at_boot=%d", ar::routeKey(c.docked),
            ar::routeKey(c.handheld), c.unmuteAtBoot ? 1 : 0);
    }

}

int main(int argc, char *argv[]) {
    ar::Config cfg = ar::loadConfig();
    g_log = cfg.log;
    u64 lastConfigPoll = nowNs();

    const u32 hv = hosversionGet();
    LOG("---- started, HOS %u.%u.%u", HOSVER_MAJOR(hv), HOSVER_MINOR(hv), HOSVER_MICRO(hv));
    logConfig(cfg);

    // Target mutes are persisted by HOS across reboots. Optionally clear them at startup
    // (the earliest point we run; equivalent to unmuting at shutdown, and also covers
    // crashes and a dead battery). Tv returns an error here on some setups, ignore it.
    if (cfg.unmuteAtBoot) {
        constexpr AudioTarget targets[] = {
            AudioTarget_Speaker, AudioTarget_Headphone, AudioTarget_Tv, AudioTarget_UsbOutputDevice,
            AudioTarget_Bluetooth,
        };
        for (auto t : targets) {
            bool muted = false;
            if (R_SUCCEEDED(audctlIsTargetMute(&muted, t)) && muted) {
                const Result rc = audctlSetTargetMute(t, false);
                LOG("unmute at boot: %s -> rc=0x%x", ar::targetName(t), rc);
            }
        }
    }

    bool docked = ar::isDocked();
    u64 settleUntil = nowNs() + SettleNs;
    u64 lastApply = 0;
    LOG("mode: %s", docked ? "docked" : "handheld");

    // The target HOS had chosen before we first overrode it in the current dock state,
    // so that switching a rule back to "System" can restore it without a redock.
    AudioTarget original = AudioTarget_Invalid;

    // For change logging.
    AudioTarget seenDefault = AudioTarget_Invalid, seenActive = AudioTarget_Invalid;
    s32 seenOutput = -1;  // cmd 10100 OutputTarget (the SetOutputTarget value)
    s32 lastOutByUs = -1; // last SetOutputTarget value we sent
    bool overriding = false;     // we have an active SetOutputTarget override
    bool btSteppedAside = false; // logged once per Bluetooth connection
    bool btReleased = false;     // sent SetOutputTarget 0 for this BT connection
    bool btWasActive = false;
    u64 btConnectedAt = 0;       // leftover overrides are only cleared shortly after connect
    bool graceLogged = false;
    ar::Route lastWant = ar::Route::Count; // to notice entering the Bluetooth rule
    bool btConnectPending = false;         // Bluetooth rule: ask HOS to connect the device once
    bool usbHeld = false;                  // USB rule: audio holds a USB audio interface
    u64 usbCheckedAt = 0;
    s32 blindApplied = -1;                 // 13.0.0-19.x: what we last set with SetOutputTarget
                                           // (-1 = unknown, apply again)
    Result statusRc = 0;                   // last cmd 10100 failure, logged once
    AudioTarget lastSetByUs = AudioTarget_Invalid;

    // Same failure over and over (e.g. USB with no DAC attached) is logged once.
    AudioTarget lastFailTarget = AudioTarget_Invalid;
    Result lastFailRc = 0;

    while (true) {
        svcSleepThread(TickNs);
        const u64 now = nowNs();

        if (now - lastConfigPoll >= ConfigPollNs) {
            const ar::Config n = ar::loadConfig();
            if (n.log != g_log) {
                g_log = n.log;
                if (g_log) {
                    ar::writeLog("sys", "---- logging enabled");
                    logConfig(n);
                    LOG("mode: %s", docked ? "docked" : "handheld");
                    seenDefault = seenActive = AudioTarget_Invalid; // force a snapshot below
                }
            }
            if (n.docked != cfg.docked || n.handheld != cfg.handheld || n.unmuteAtBoot != cfg.unmuteAtBoot) {
                logConfig(n);
            }
            cfg = n;
            lastConfigPoll = now;
        }

        // observe what HOS is doing (logging only)
        if (g_log) {
            AudioTarget def = AudioTarget_Invalid;
            audctlGetDefaultTarget(&def);
            const AudioTarget act = activeTarget();

            ar::AudioStatus st = {};
            const Result src = ar::getAudioStatus(&st);
            const s32 out = R_SUCCEEDED(src) ? st.outputTarget : -1;
            if (R_FAILED(src) && src != statusRc) {
                LOG("%s (rc=0x%x), output target not shown", ar::forceWithoutReadback()
                    ? "no output readback on this firmware, forcing without it" : "audio status failed", src);
            }
            statusRc = R_FAILED(src) ? src : 0;

            if (def != seenDefault || act != seenActive || out != seenOutput) {
                const bool ours = (def == lastSetByUs && def != seenDefault) ||
                                  (out == lastOutByUs && out != seenOutput);
                char ob[24];
                LOG("targets: default=%s active=%s output=%s%s", ar::targetName(def), ar::targetName(act),
                    R_FAILED(src) ? "n/a" : ar::outputName(out, ob, sizeof(ob)),
                    seenDefault == AudioTarget_Invalid ? "" : (ours ? "  (set by us)" : "  (changed by HOS)"));
                if (R_SUCCEEDED(src)) {
                    LOG("    status: channels=%d headphone_power_limited=%u bt vol=%d mute=%u",
                        st.outputChannelCount, st.headphonePowerLimited, st.btVolume, st.btMute);
                }
                logSnapshot();
                if (act == AudioTarget_Bluetooth || out == ar::StatusOutputBluetooth) {
                    ar::logBluetoothDebugInfo("sys");
                }
                seenDefault = def;
                seenActive = act;
                seenOutput = out;
            }
        }

        // USB safety (every tick, also during settle and boot grace)
        // If the output is USB audio (4) but the USB audio device is gone, or the console
        // is just being (un)docked (the dock's USB ports go with it), hand the output back
        // to HOS at once instead of waiting for HOS's own reset: audio left on a missing
        // USB device can freeze the console.
        {
            ar::AudioStatus us = {};
            bool onUsb = false;
            if (R_SUCCEEDED(ar::getAudioStatus(&us))) { onUsb = us.outputTarget == s32(AudioTarget_UsbOutputDevice); }
            else { if (ar::forceWithoutReadback()) { onUsb = blindApplied == s32(AudioTarget_UsbOutputDevice); } }
            if (onUsb) {
                const bool dockChange = ar::isDocked() != docked;
                const bool held = !dockChange && ar::usbAudioStreamingAcquired();
                if (dockChange || !held) {
                    const Result rc = audctlSetOutputTarget(AudioTarget(0));
                    LOG("output is USB audio but %s: SetOutputTarget 0 -> rc=0x%x",
                        dockChange ? "the console is being (un)docked" : "no USB audio device is in use", rc);
                    overriding = false;
                    lastOutByUs = 0;
                    blindApplied = 0;
                if (!dockChange) { usbHeld = false; }
                }
            }
        }

        // enforce
        const bool d = ar::isDocked();
        if (d != docked) {
            docked = d;
            settleUntil = now + SettleNs;
            original = AudioTarget_Invalid; // HOS picks a fresh default for the new state
            lastSetByUs = AudioTarget_Invalid;
            lastWant = ar::Route::Count;
            blindApplied = -1; // HOS resets the output on dock changes
            LOG("mode: %s (waiting %llu ms for HOS to settle)", docked ? "docked" : "handheld",
                (unsigned long long)(SettleNs / 1'000'000ULL));
            continue;
        }
        if (now < settleUntil) continue;
        if (now < BootGraceNs) {
            if (!graceLogged) {
                LOG("boot grace: not forcing anything until %llu s of uptime",
                    (unsigned long long)(BootGraceNs / 1'000'000'000ULL));
                graceLogged = true;
            }
            continue;
        }

        const ar::Route want = docked ? cfg.docked : cfg.handheld;
        const AudioTarget target = ar::toTarget(want);

        // Entering the Bluetooth rule (rule changed, redock, or first check after boot):
        // connect the device once. If it's off, HOS/the device reconnect on their own later.
        if (want != lastWant) {
            btConnectPending = (want == ar::Route::Bluetooth);
            lastWant = want;
        }

        ar::AudioStatus st = {};
        const bool haveStatus = R_SUCCEEDED(ar::getAudioStatus(&st));
        const bool blind = !haveStatus && ar::forceWithoutReadback();

        if (haveStatus || blind) {
            // override path: SetOutputTarget (cmd 15), read back via cmd 10100
            // (13.0.0-19.x: no readback, "blind" tracks what we set; see the header.)
            // GetActiveOutputTarget keeps reporting HOS's own choice (it said Bluetooth
            // while the override played on the speakers), so it tells us when Bluetooth
            // audio is connected. Forcing away from Bluetooth isn't wanted, and forcing
            // back to it (value 5) only gave a hiss, so step aside while it's connected.
            const bool bt = activeTarget() == AudioTarget_Bluetooth;

            if (want == ar::Route::Bluetooth) {
                // Release any override first: a device attached while SetOutputTarget is in
                // effect comes up broken (no sound, sequence type Invalid).
                if (overriding && !bt) {
                    const Result rc = audctlSetOutputTarget(AudioTarget(0));
                    LOG("rule is Bluetooth: releasing override (SetOutputTarget 0) -> rc=0x%x", rc);
                    overriding = false;
                    lastOutByUs = 0;
                    blindApplied = 0;
                    continue; // connect on a later tick, once audio has switched back
                }
                if (btConnectPending && !bt) {
                    btConnectPending = false;
                    BtdrvAddress addr = {};
                    if (ar::findBtDevice(&addr)) {
                        const u8 *a = addr.address;
                        const Result rc = ar::connectBtDevice(addr);
                        LOG("rule is Bluetooth: connecting %02x-%02x-%02x-%02x-%02x-%02x -> rc=0x%x",
                            a[0], a[1], a[2], a[3], a[4], a[5], rc);
                    } else {
                        LOG("rule is Bluetooth: no paired Bluetooth audio device");
                    }
                }
                if (bt) { btConnectPending = false; }
                if (!bt) { continue; } // nothing to force; HOS picks speakers/jack meanwhile
            }

            if (!bt) { btSteppedAside = false; btReleased = false; }
            if (!bt && btWasActive) { blindApplied = -1; } // HOS picked a new output on disconnect
            if (bt && !btWasActive) { btConnectedAt = now; }
            btWasActive = bt;

            // Only right after connecting: later on, a non-Bluetooth output is a manual
            // choice ("Switch output now") and must be left alone.
            constexpr u64 BtReleaseWindowNs = 7'000'000'000ULL;
            if (bt && now - btConnectedAt > BtReleaseWindowNs) { btReleased = true; }

            if (bt) {
                // Hand the output back to HOS once per Bluetooth connection if it was
                // forced anywhere (by us, the overlay, or a previous run).
                if (!btSteppedAside) {
                    LOG("Bluetooth audio connected: leaving output to HOS");
                    btSteppedAside = true;
                }

                // Only undo an override this module set itself (a rule forced before Bluetooth
                // connected), and only after HOS has had 2 s to finish its own switch: it
                // briefly reports Speakers(1) during every Bluetooth attach.
                constexpr u64 BtSettleNs = 2'000'000'000ULL;
                if (!btReleased && overriding && now - btConnectedAt >= BtSettleNs &&
                    (blind || st.outputTarget != ar::StatusOutputBluetooth))
                {
                    char ob[24] = "forced";
                    const Result rc = audctlSetOutputTarget(AudioTarget(0));
                    LOG("output is %s while Bluetooth is connected: SetOutputTarget 0 -> rc=0x%x",
                        blind ? ob : ar::outputName(st.outputTarget, ob, sizeof(ob)), rc);
                    btReleased = true;
                    blindApplied = 0;
                }
                if (btReleased) { overriding = false; }
                continue;
            }

            // USB rule: only while audio holds a USB audio streaming interface (checked at
            // most every 2 s). Without one it acts like System until the device is back.
            if (want == ar::Route::Usb) {
                if (usbCheckedAt == 0 || now - usbCheckedAt >= ReapplyGapNs) {
                    const bool held = ar::usbAudioStreamingAcquired();
                    if (held != usbHeld) {
                        LOG("USB audio device %s", held ? "in use by audio: rule applies"
                                                        : "not in use by audio: rule waits, HOS decides");
                    }
                    if (held && !usbHeld) { blindApplied = -1; }  // (re)attached: apply again
                    usbHeld = held;
                    usbCheckedAt = now;
                }
            }

            if (want == ar::Route::System || (want == ar::Route::Usb && !usbHeld)) {
                if (overriding) {
                    // Value 0 hands the choice back to HOS (speakers, jack or Bluetooth).
                    const Result rc = audctlSetOutputTarget(AudioTarget(0));
                    LOG("releasing override (SetOutputTarget 0) -> rc=0x%x", rc);
                    overriding = false;
                    lastOutByUs = 0;
                    blindApplied = 0;
                }
                continue;
            }

            if ((blind ? blindApplied : st.outputTarget) == s32(target)) { overriding = true; continue; }
            if (lastApply != 0 && now - lastApply < ReapplyGapNs) { continue; }

            const Result rc = audctlSetOutputTarget(target);
            char ob[24] = "unknown";
            if (R_SUCCEEDED(rc) || target != lastFailTarget || rc != lastFailRc) {
                LOG("forcing output %s (was %s) -> rc=0x%x%s", ar::targetName(target),
                    blind ? ob : ar::outputName(st.outputTarget, ob, sizeof(ob)), rc,
                    R_FAILED(rc) ? "  (retrying every 2 s, not logged again)" : "");
            }
            if (R_FAILED(rc)) { lastFailTarget = target; lastFailRc = rc; }
            else { lastFailTarget = AudioTarget_Invalid; lastFailRc = 0; overriding = true;
                   blindApplied = s32(target); }
            lastOutByUs = s32(target);
            lastApply = now;
            if (R_SUCCEEDED(rc) && target == AudioTarget_Speaker) { unmuteSpeakers(); }
            continue;
        }

        // fallback path (below 13.0.0): SetDefaultTarget, Speaker/Tv only
        AudioTarget current = AudioTarget_Invalid;
        if (R_FAILED(audctlGetDefaultTarget(&current))) { continue; }

        if (want == ar::Route::System || want == ar::Route::Bluetooth || want == ar::Route::Usb) {
            // Rule was switched back to System while we were overriding: hand back control.
            if (original != AudioTarget_Invalid) {
                if (current != original) {
                    const Result rc = audctlSetDefaultTarget(original, 0, 0);
                    LOG("rule is System again: restoring %s -> rc=0x%x", ar::targetName(original), rc);
                    lastSetByUs = original;
                }
                original = AudioTarget_Invalid;
            }
            continue;
        }

        if (current == target) { continue; }
        if (lastApply != 0 && now - lastApply < ReapplyGapNs) { continue; } // don't fight HOS in a tight loop

        if (original == AudioTarget_Invalid) {
            original = current;
        }

        const Result rc = audctlSetDefaultTarget(target, 0, 0);
        if (R_SUCCEEDED(rc) || target != lastFailTarget || rc != lastFailRc) {
            LOG("forcing default %s (was %s) -> rc=0x%x%s", ar::targetName(target), ar::targetName(current), rc,
                R_FAILED(rc) ? "  (retrying every 2 s, not logged again)" : "");
        }
        if (R_FAILED(rc)) { lastFailTarget = target; lastFailRc = rc; }
        else { lastFailTarget = AudioTarget_Invalid; lastFailRc = 0; }
        lastSetByUs = target;
        lastApply = now;
        if (R_SUCCEEDED(rc) && target == AudioTarget_Speaker) { unmuteSpeakers(); }
    }

    return 0;
}
