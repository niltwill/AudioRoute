// AudioRoute overlay (libultrahand)

#define NDEBUG
#define TESLA_INIT_IMPL

#ifdef USE_EXCEPTION_WRAP
#include <exception_wrap.hpp>
#endif

#include <tesla.hpp>

#include <algorithm>
#include <iterator>
#include <cstdio>
#include <cctype>
#include <string>
#include <sys/stat.h>

#include "audioroute_config.hpp"

namespace {

    constexpr u64 RefreshNs = 500'000'000ULL;
    constexpr const char *SysmoduleExefs = "sdmc:/atmosphere/contents/420000000000A0D1/exefs.nsp";

    // Mirrors config.log, so overlay actions land in the same log as the sysmodule's.
    bool g_log = false;
    #define LOG(...) do { if (g_log) ar::writeLog("ovl", __VA_ARGS__); } while (0)

    enum class SvcState { Running, Stopped, NotInstalled };

    SvcState sysmoduleState() {
        u64 pid = 0;
        if (R_SUCCEEDED(pmdmntGetProcessId(&pid, ar::SysmoduleProgramId)) && pid != 0) {
            return SvcState::Running;
        }
        struct stat st;
        return stat(SysmoduleExefs, &st) == 0 ? SvcState::Stopped : SvcState::NotInstalled;
    }

    const char *svcStateName(SvcState s) {
        switch (s) {
            case SvcState::Running: return "Running";
            case SvcState::Stopped: return "Stopped";
            default: return "Not installed";
        }
    }

    // What is actually playing right now. Prefers cmd 10100's OutputTarget, which also
    // reflects SetOutputTarget; then GetActiveOutputTarget (13.0.0+); then the default.
    AudioTarget activeTarget() {
        ar::AudioStatus st;
        if (R_SUCCEEDED(ar::getAudioStatus(&st)) && st.outputTarget >= AudioTarget_Speaker
                                                 && st.outputTarget <= AudioTarget_Bluetooth) {
            return AudioTarget(st.outputTarget);
        }
        AudioTarget t = AudioTarget_Invalid;
        if (hosversionAtLeast(13, 0, 0) && R_SUCCEEDED(audctlGetActiveOutputTarget(&t))) {
            return t;
        }
        audctlGetDefaultTarget(&t);
        return t;
    }

    // channels (audctl output mode)
    // AudioOutputMode: 1 mono, 2 stereo, 3 5.1 (6ch), 4 auto. From audio 23.6.0 (16.1.0 and
    // 19.0.1 are the same; 16.1.0: cmd 9/10/14 at 0x7100021928/0x7100021980/0x71000218e8,
    // FUN_7100024e04; 19.0.1: 0x7100022864/0x71000228bc/0x7100022824, FUN_71000253e4):
    //  - cmd 9/10/14 take only targets: 1 speakers, 3 TV, 4 USB, 5 Bluetooth (mask 0x3a);
    //    wired headphones (2) get 0x6ac. cmd 13 returns 0 for them.
    //  - TV takes modes 1-4, every other output only 1-2 (mono/stereo). A mode outside that
    //    is ignored WITHOUT an error (FUN_7100028c70 / FUN_7100028d80), so each set is
    //    checked by reading it back.
    //  - cmd 14 SetOutputModeSetting stores the mode in system settings (FUN_7100029960 ->
    //    settings, kept across reboots, same as System Settings' "TV Sound") and notifies
    //    audio's listeners; cmd 10 SetAudioOutputMode applies it to the running output
    //    (forced to mono while "Mono audio" is on). Both are called.
    constexpr AudioOutputMode ChannelCycle[] = {
        AudioOutputMode_PcmAuto, AudioOutputMode_Pcm2ch, AudioOutputMode_Pcm1ch, AudioOutputMode_Pcm6ch,
    };

    const char *channelName(AudioOutputMode m) {
        switch (m) {
            case AudioOutputMode_Pcm1ch: return "Mono";
            case AudioOutputMode_Pcm2ch: return "Stereo";
            case AudioOutputMode_Pcm6ch: return "5.1";
            case AudioOutputMode_PcmAuto: return "Auto";
            default: return "?";
        }
    }

    bool channelsAdjustable(AudioTarget t) {
        return t == AudioTarget_Speaker || t == AudioTarget_Tv ||
               t == AudioTarget_UsbOutputDevice || t == AudioTarget_Bluetooth;
    }

    // Cycles the output mode of the output playing now; returns text for the item.
    const char *cycleChannels(AudioTarget target, char *buf, size_t len) {
        if (target < AudioTarget_Speaker || target > AudioTarget_Bluetooth) { return "no output"; }
        if (!channelsAdjustable(target)) { return "Stereo (fixed)"; }
        AudioOutputMode cur = AudioOutputMode_Invalid;
        Result rc = audctlGetOutputModeSetting(&cur, target);
        ar::writeLog("ovl", "channels %s: setting rc=0x%x mode=%u", ar::targetName(target), rc, unsigned(cur));

        size_t idx = 0;
        for (size_t i = 0; i < std::size(ChannelCycle); i++) {
            if (ChannelCycle[i] == cur) idx = i;
        }

        for (size_t step = 1; step < std::size(ChannelCycle); step++) {
            const AudioOutputMode next = ChannelCycle[(idx + step) % std::size(ChannelCycle)];
            rc = audctlSetOutputModeSetting(target, next);
            AudioOutputMode back = AudioOutputMode_Invalid;
            audctlGetOutputModeSetting(&back, target);
            ar::writeLog("ovl", "channels %s: SetOutputModeSetting(%s) rc=0x%x, reads back %u",
                         ar::targetName(target), channelName(next), rc, unsigned(back));
            if (R_FAILED(rc) || back != next) { continue; }  // not taken by this output
            const Result r1 = audctlSetAudioOutputMode(target, next);

            // audio's status snapshot (channel count) only updates every few hundred ms:
            // wait up to 1 s for it to show the new count (1 mono, 2 stereo, 6 for 5.1).
            const s32 want = next == AudioOutputMode_Pcm1ch ? 1 : next == AudioOutputMode_Pcm2ch ? 2
                           : next == AudioOutputMode_Pcm6ch ? 6 : 0;
            ar::AudioStatus st = {};
            bool haveSt = false;
            for (int i = 0; i < 10; i++) {
                svcSleepThread(100'000'000ULL);
                haveSt = R_SUCCEEDED(ar::getAudioStatus(&st));
                if (!haveSt || want == 0 || st.outputChannelCount == want) { break; }
            }

            AudioOutputMode now = AudioOutputMode_Invalid;
            const Result r2 = audctlGetAudioOutputMode(&now, target);
            ar::writeLog("ovl", "    SetAudioOutputMode rc=0x%x; in effect: rc=0x%x mode=%u, channel count=%d",
                         r1, r2, unsigned(now), haveSt ? st.outputChannelCount : -1);
            std::snprintf(buf, len, "%s (%s)", channelName(next), ar::targetName(target));
            return buf;
        }
        return "not supported";
    }

    // "Switch output now" cycle: 0 = Auto (HOS decides), then AudioTarget values.
    // On HOS 23.6.0: 1 speakers, 2 wired headphones, 3 TV/HDMI, 4 USB audio (offered only
    // when audio has acquired a USB audio streaming interface: forcing 4 otherwise freezes
    // the console, both with nothing attached and with a device HOS didn't accept),
    // 5 (Bluetooth) only hisses, 6+ crashes the audio service.
    constexpr u32 SwitchTargets[] = { 1, 2, 3, 4, 0 };

    // Leaving / returning to Bluetooth.
    // SetOutputTarget must never be used to leave a connected device: on HOS 23.6.0 audio
    // stops the stream but its output controller isn't told, so coming back never restarts
    // it, and both audio's and bluetooth's send paths stay stalled until reboot (even a
    // later disconnect/reconnect only brings back a stream with broken volume). Instead we
    // let HOS drop and re-establish the device with btm:sys DisconnectAudioDevice /
    // ConnectAudioDevice, the calls System Settings uses; audio then runs its normal
    // detach/attach, with working sound and volume.
    BtdrvAddress g_btAddr = {};
    bool g_haveBtAddr = false;

    bool bluetoothConnected(BtmAudioDevice *dev = nullptr) {
        if (R_FAILED(btmsysInitialize())) { return false; }
        BtmAudioDevice devs[4] = {};
        s32 n = 0;
        const bool ok = R_SUCCEEDED(btmsysGetConnectedAudioDevices(devs, 4, &n)) && n > 0;
        if (ok) {
            g_btAddr = devs[0].addr; g_haveBtAddr = true;
            if (dev) { *dev = devs[0]; }
        }
        btmsysExit();
        return ok;
    }

    // Device to reconnect: the one we disconnected, else the one audio last reported,
    // else the first paired audio device.
    bool findDeviceAddress(BtdrvAddress *out) {
        if (g_haveBtAddr) { *out = g_btAddr; return true; }
        return ar::findBtDevice(out);
    }

    bool disconnectBluetoothDevice() {
        Result rc = btmsysInitialize();
        if (R_FAILED(rc)) { ar::writeLog("ovl", "bt disconnect: btm:sys rc=0x%x", rc); return false; }
        BtmAudioDevice devs[4] = {};
        s32 n = 0;
        bool any = false;
        if (R_SUCCEEDED(btmsysGetConnectedAudioDevices(devs, 4, &n))) {
            for (s32 i = 0; i < n && i < 4; i++) {
                const u8 *a = devs[i].addr.address;
                g_btAddr = devs[i].addr; g_haveBtAddr = true;
                rc = btmsysDisconnectAudioDevice(devs[i].addr);
                ar::writeLog("ovl", "bt disconnect: %.32s %02x-%02x-%02x-%02x-%02x-%02x rc=0x%x",
                             devs[i].name, a[0], a[1], a[2], a[3], a[4], a[5], rc);
                any |= R_SUCCEEDED(rc);
            }
        }
        btmsysExit();
        if (!any) { return false; }

        // Wait (up to 3 s) until audio has moved off Bluetooth.
        for (int i = 0; i < 30; i++) {
            AudioTarget t = AudioTarget_Invalid;
            if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&t); }
            if (t != AudioTarget_Bluetooth) { break; }
            svcSleepThread(100'000'000ULL);
        }
        return true;
    }

    const char *connectBluetoothDevice() {
        BtdrvAddress addr = {};
        if (!findDeviceAddress(&addr)) { ar::writeLog("ovl", "bt connect: no known device"); return "no device"; }

        // A device attached while an output is forced comes up broken (no sound), so hand
        // the output back to HOS first. With the device connected the sysmodule steps aside;
        // its rule takes over again after a disconnect.
        ar::AudioStatus st;
        const bool forced = R_SUCCEEDED(ar::getAudioStatus(&st))
            ? (st.outputTarget >= AudioTarget_Speaker && st.outputTarget <= AudioTarget_UsbOutputDevice)
            : ar::forceWithoutReadback(); // can't tell on 13.0.0-19.x, release to be safe

        if (forced) {
            const Result r0 = audctlSetOutputTarget(AudioTarget(0));
            ar::writeLog("ovl", "bt connect: releasing forced output first (SetOutputTarget 0) rc=0x%x", r0);
            svcSleepThread(300'000'000ULL);
        }
        Result rc = btmsysInitialize();
        if (R_FAILED(rc)) { ar::writeLog("ovl", "bt connect: btm:sys rc=0x%x", rc); return "no access"; }
        const u8 *a = addr.address;
        rc = btmsysConnectAudioDevice(addr);
        ar::writeLog("ovl", "bt connect: %02x-%02x-%02x-%02x-%02x-%02x rc=0x%x", a[0], a[1], a[2], a[3], a[4], a[5], rc);
        const char *status = "failed";
        if (R_SUCCEEDED(rc)) {
            bool busy = true;
            for (int i = 0; i < 100 && busy; i++) {   // up to 10 s (device must be on)
                svcSleepThread(100'000'000ULL);
                if (R_FAILED(btmsysIsConnectingAudioDevice(&busy))) { break; }
            }
            BtmAudioDevice devs[4] = {}; s32 n = 0;
            btmsysGetConnectedAudioDevices(devs, 4, &n);
            ar::writeLog("ovl", "bt connect: connected devices=%d", n);
            status = n > 0 ? "Connected" : "not found (device on?)";
        }
        btmsysExit();
        return status;
    }

    // Bluetooth included: with BT audio active, leaving it out meant the toggle could
    // mute the other outputs but never showed them as muted, so they stayed muted.
    constexpr AudioTarget MuteTargets[] = {
        AudioTarget_Speaker, AudioTarget_Headphone, AudioTarget_Tv, AudioTarget_UsbOutputDevice,
        AudioTarget_Bluetooth,
    };

    // "All muted" = every output that answers reports muted (TV errors on some setups).
    bool allMuted() {
        bool any = false;
        for (auto t : MuteTargets) {
            bool m = false;
            if (R_FAILED(audctlIsTargetMute(&m, t))) { continue; }
            if (!m) { return false; }
            any = true;
        }
        return any;
    }

}

class MainGui : public tsl::Gui {
public:
    MainGui() {
        m_cfg = ar::loadConfig(); // libultrahand keeps sdmc mounted for the overlay's lifetime
        g_log = m_cfg.log;
        if (R_FAILED(audctlGetTargetVolumeMin(&m_volMin))) { m_volMin = 0; }
        if (R_FAILED(audctlGetTargetVolumeMax(&m_volMax))) { m_volMax = 15; }
        if (m_volMax <= m_volMin) { m_volMax = m_volMin + 1; }
    }

    tsl::elm::Element *createUI() override {
        auto *frame = new tsl::elm::OverlayFrame("AudioRoute", APP_VERSION);
        auto *list  = new tsl::elm::List();

        // Status
        list->addItem(new tsl::elm::CategoryHeader("Status"));
        m_modeItem = new tsl::elm::ListItem("Console mode");
        m_activeItem = new tsl::elm::ListItem("Output now");
        list->addItem(m_modeItem);
        list->addItem(m_activeItem);

        m_serviceItem = new tsl::elm::ListItem("Background service");
        m_serviceItem->setClickListener([this](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            toggleService();
            return true;
        });
        list->addItem(m_serviceItem);

        // Rules
        list->addItem(new tsl::elm::CategoryHeader("Output rules (A to cycle)"));
        list->addItem(makeRuleItem("When docked", &ar::Config::docked, true));
        list->addItem(makeRuleItem("When handheld", &ar::Config::handheld, false));

        // Current output
        list->addItem(new tsl::elm::CategoryHeader("Current output"));

        // Smooth 0-100 % bar, mapped onto the console's volume steps (0-15 by default).
        m_volume = new tsl::elm::TrackBar("", false, false, true, "Volume", "%");
        m_volume->setValueChangedListener([this](u16 pct) {
            const s32 range = m_volMax - m_volMin;
            const s32 v = m_volMin + (s32(pct) * range + 50) / 100;
            if (v == m_lastVolStep) { return; }
            m_lastVolStep = v;
            const AudioTarget t = activeTarget();
            const Result rc = audctlSetTargetVolume(t, v);
            LOG("volume %s -> %d/%d (%u%%) rc=0x%x", ar::targetName(t), v, m_volMax, pct, rc);
        });
        list->addItem(m_volume);

        m_mute = new tsl::elm::ToggleListItem("Mute all outputs", false);
        m_mute->setStateChangedListener([this](bool on) {
            m_muted = on;
            for (auto t : MuteTargets) {
                const Result rc = audctlSetTargetMute(t, on); // a missing device just returns an error
                LOG("mute %s=%s rc=0x%x", ar::targetName(t), on ? "on" : "off", rc);
            }
        });
        list->addItem(m_mute);

        // HOS saves target mutes across reboots; the sysmodule can clear them when it starts.
        auto *bootUnmute = new tsl::elm::ToggleListItem("Unmute all at startup", m_cfg.unmuteAtBoot);
        bootUnmute->setStateChangedListener([this](bool on) {
            m_cfg.unmuteAtBoot = on;
            ar::saveConfig(m_cfg);
            LOG("unmute at startup -> %s", on ? "on" : "off");
        });
        list->addItem(bootUnmute);

        // One-shot SetOutputTarget, independent of the rules. With the background service
        // running, a rule other than System re-applies itself, so use System rules for
        // manual switching. Bluetooth (5) isn't offered: forcing 5 gave a hiss; leaving a
        // connected Bluetooth device is done by disconnecting it (below). USB (4) is offered
        // for a USB audio device on the dock; don't pick it with nothing attached.
        auto *switchNow = new tsl::elm::ListItem("Switch output now", "-");
        switchNow->setClickListener([this, switchNow](u64 keys) {
            if (!(keys & KEY_A)) { return false; }

            // Leaving a connected Bluetooth device: disconnect it the HOS way first (see
            // disconnectBluetoothDevice), never SetOutputTarget around it.
            AudioTarget hosNow = AudioTarget_Invalid;
            if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&hosNow); }
            if (hosNow == AudioTarget_Bluetooth) {
                LOG("switch now: Bluetooth active, disconnecting the device first");
                if (!disconnectBluetoothDevice()) {
                    switchNow->setValue("BT disconnect failed");
                    return true;
                }
            }
            if (!ar::canSetOutputTarget()) {
                switchNow->setValue("needs 13.0.0+");
                return true;
            }
            m_switchIdx = (m_switchIdx + 1) % std::size(SwitchTargets);
            u32 raw = SwitchTargets[m_switchIdx];

            // USB only when audio has taken a USB audio streaming interface; otherwise
            // forcing 4 freezes the console. Skip to the next choice (Auto).
            if (raw == AudioTarget_UsbOutputDevice && !ar::usbAudioStreamingAcquired()) {
                LOG("switch now: USB skipped, no USB audio interface is in use by audio "
                    "(see \"Dump USB info\")");
                m_switchIdx = (m_switchIdx + 1) % std::size(SwitchTargets);
                raw = SwitchTargets[m_switchIdx];
            }

            ar::AudioStatus st;
            s32 before = -1;
            if (R_SUCCEEDED(ar::getAudioStatus(&st))) { before = st.outputTarget; }
            const Result rc = audctlSetOutputTarget(AudioTarget(raw));

            // Wait (up to 1 s) for cmd 10100 to report a change; 300 ms was sometimes too short.
            char ob[24] = "n/a";
            for (int i = 0; i < 20; i++) {
                svcSleepThread(50'000'000ULL);
                if (R_SUCCEEDED(ar::getAudioStatus(&st)) && st.outputTarget != before) { break; }
            }
            if (R_SUCCEEDED(ar::getAudioStatus(&st))) { ar::outputName(st.outputTarget, ob, sizeof(ob)); }

            AudioTarget hosAct = AudioTarget_Invalid;
            if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&hosAct); }
            LOG("switch now: SetOutputTarget(%u) rc=0x%x -> output=%s hos_active=%s (docked=%d)",
                raw, rc, ob, ar::targetName(hosAct), ar::isDocked() ? 1 : 0);
            switchNow->setValue(R_FAILED(rc) ? "error" : raw == 0 ? "Auto" : ar::targetName(AudioTarget(raw)));
            refresh();
            return true;
        });
        list->addItem(switchNow);

        // Channels of the output playing now: Auto / Stereo / Mono / 5.1, as it allows.
        m_chItem = new tsl::elm::ListItem("Channels", "-");
        m_chItem->setClickListener([this](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            static char buf[48];
            m_chItem->setValue(cycleChannels(activeTarget(), buf, sizeof(buf)));
            m_chMsgUntil = armTicksToNs(armGetSystemTick()) + 3'000'000'000ULL;
            return true;
        });
        list->addItem(m_chItem);

        // Connect/disconnect the Bluetooth device through HOS (same as System Settings).
        m_btItem = new tsl::elm::ListItem("Bluetooth device", "-");
        m_btItem->setClickListener([this](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            if (bluetoothConnected()) {
                m_btItem->setValue(disconnectBluetoothDevice() ? "Disconnected" : "failed");
            } else {
                m_btItem->setValue(connectBluetoothDevice());
            }
            m_btMsgUntil = armTicksToNs(armGetSystemTick()) + 3'000'000'000ULL;
            refresh();
            return true;
        });
        list->addItem(m_btItem);

        auto *test = new tsl::elm::ListItem("Play test sound");
        test->setClickListener([](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            // Works even with Ultrahand's sound effects turned off: start the player ourselves.
            ult::Audio::initialize();
            ult::Audio::playNotificationSound();
            LOG("test sound on %s", ar::targetName(activeTarget()));
            return true;
        });
        list->addItem(test);

        // Debug
        list->addItem(new tsl::elm::CategoryHeader("Debug"));
        auto *logToggle = new tsl::elm::ToggleListItem("Debug log", m_cfg.log);
        logToggle->setStateChangedListener([this](bool on) {
            if (!on) { LOG("logging disabled"); }
            m_cfg.log = on;
            g_log = on;
            ar::saveConfig(m_cfg);
            if (on) { LOG("logging enabled from overlay"); }
        });
        list->addItem(logToggle);
        list->addItem(new tsl::elm::ListItem("File", "config/audioroute/log.txt"));

        // Dump USB info
        auto *usbDump = new tsl::elm::ListItem("Dump USB info");
        usbDump->setClickListener([usbDump](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            ar::logUsbInfo("ovl");
            usbDump->setValue(ar::usbAudioStreamingAcquired() ? "USB audio in use" : "no USB audio in use");
            return true;
        });
        list->addItem(usbDump);

        // audctl cmd 40 category 0: the audio sysmodule's own Bluetooth audio report.
        auto *btDump = new tsl::elm::ListItem("Dump Bluetooth info");
        btDump->setClickListener([](u64 keys) {
            if (!(keys & KEY_A)) { return false; }
            ar::writeLog("ovl", "Bluetooth debug info (audctl cmd 40):");
            ar::logBluetoothDebugInfo("ovl");
            return true;
        });
        list->addItem(btDump);

        frame->setContent(list);
        refresh();
        return frame;
    }

    void update() override {
        const u64 now = armTicksToNs(armGetSystemTick());
        if (now - m_lastRefresh < RefreshNs) { return; }
        m_lastRefresh = now;
        refresh();
    }

private:
    tsl::elm::ListItem *makeRuleItem(const char *label, ar::Route ar::Config::*field, bool forDocked) {
        auto *item = new tsl::elm::ListItem(label, ar::routeName(m_cfg.*field));
        item->setClickListener([this, item, field, forDocked](u64 keys) {
            if (!(keys & KEY_A)) { return false; }

            m_cfg.*field = ar::nextRoute(m_cfg.*field, m_btPaired, ar::usbAudioStreamingAcquired());
            item->setValue(ar::routeName(m_cfg.*field));
            ar::saveConfig(m_cfg);
            LOG("rule %s -> %s", forDocked ? "docked" : "handheld", ar::routeKey(m_cfg.*field));

            // With the sysmodule running it is the only writer (it remembers what HOS had
            // chosen, so "System" can be restored). Without it, apply once ourselves.
            AudioTarget hosNow = AudioTarget_Invalid;
            if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&hosNow); }
            if (sysmoduleState() != SvcState::Running && forDocked == ar::isDocked() &&
                hosNow == AudioTarget_Bluetooth) {
                // Like the sysmodule: never SetOutputTarget around a connected Bluetooth
                // device (that leaves it with broken volume until reboot).
                LOG("no sysmodule: Bluetooth device connected, rule not applied");
            } else if (sysmoduleState() != SvcState::Running && forDocked == ar::isDocked()) {
                const AudioTarget t = ar::toTarget(m_cfg.*field);
                if (m_cfg.*field == ar::Route::Bluetooth) {
                    // Release, then let HOS connect the device (never SetOutputTarget 5).
                    if (ar::canSetOutputTarget()) { audctlSetOutputTarget(AudioTarget(0)); }
                    AudioTarget hosAct = AudioTarget_Invalid;
                    if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&hosAct); }
                    if (hosAct != AudioTarget_Bluetooth) {
                        svcSleepThread(300'000'000ULL);
                        BtdrvAddress addr = {};
                        if (findDeviceAddress(&addr)) {
                            const Result rc = ar::connectBtDevice(addr);
                            LOG("no sysmodule: connect Bluetooth device rc=0x%x", rc);
                        }
                    }
                } else if (m_cfg.*field == ar::Route::Usb && !ar::usbAudioStreamingAcquired()) {
                    LOG("no sysmodule: USB rule not applied, no USB audio device in use by audio");
                } else if (ar::canSetOutputTarget()) {
                    // Same call the sysmodule uses; 0 (System) hands control back to HOS.
                    const Result rc = audctlSetOutputTarget(t);
                    LOG("no sysmodule: SetOutputTarget %u rc=0x%x", unsigned(t), rc);
                } else if (t != AudioTarget_Invalid) {
                    const Result rc = audctlSetDefaultTarget(t, 0, 0);
                    LOG("no sysmodule: set default %s rc=0x%x", ar::targetName(t), rc);
                }
            }
            return true;
        });
        return item;
    }

    void toggleService() {
        const SvcState s = sysmoduleState();
        Result rc = 0;
        if (s == SvcState::Running) {
            rc = pmshellTerminateProgram(ar::SysmoduleProgramId);
            LOG("stop sysmodule rc=0x%x", rc);
        } else if (s == SvcState::Stopped) {
            const NcmProgramLocation loc = { .program_id = ar::SysmoduleProgramId, .storageID = NcmStorageId_None, .pad = {} };
            u64 pid = 0;
            rc = pmshellLaunchProgram(0, &loc, &pid);
            LOG("start sysmodule rc=0x%x pid=%llu", rc, (unsigned long long)pid);
        }
        refresh();
    }

    void refresh() {
        const bool docked = ar::isDocked();
        const AudioTarget active = activeTarget();
        const SvcState svc = sysmoduleState();

        m_modeItem->setValue(docked ? "Docked" : "Handheld");
        AudioTarget hosAct = AudioTarget_Invalid;
        if (hosversionAtLeast(13, 0, 0)) { audctlGetActiveOutputTarget(&hosAct); }
        if (svc == SvcState::Running && hosAct == AudioTarget_Bluetooth) {
            m_activeItem->setValue("Bluetooth (rules paused)");
        } else {
            m_activeItem->setValue(ar::targetName(active));
        }
        m_serviceItem->setValue(svcStateName(svc), svc != SvcState::Running);

        if (armTicksToNs(armGetSystemTick()) > m_chMsgUntil) {
            const AudioTarget out = activeTarget();
            AudioOutputMode m = AudioOutputMode_Invalid;
            if (out == AudioTarget_Headphone) {
                m_chItem->setValue("Stereo (fixed)");
            } else if (channelsAdjustable(out) && R_SUCCEEDED(audctlGetOutputModeSetting(&m, out))) {
                m_chItem->setValue(channelName(m));
            } else {
                m_chItem->setValue("-");
            }
        }

        // Device state from audio's active target; keep a click's result visible for 3 s.
        if (armTicksToNs(armGetSystemTick()) > m_btMsgUntil) {
            m_btItem->setValue(hosAct == AudioTarget_Bluetooth ? "Connected" : "Not connected");
        }

        s32 vol = 0;
        if (R_SUCCEEDED(audctlGetTargetVolume(&vol, active))) {
            vol = std::clamp(vol, m_volMin, m_volMax);
            if (vol != m_lastVolStep) { // only move the bar when the real volume changed
                m_lastVolStep = vol;
                m_volume->setProgress(u16(((vol - m_volMin) * 100 + (m_volMax - m_volMin) / 2) / (m_volMax - m_volMin)));
            }
        }

        const bool muted = allMuted();
        if (muted != m_muted) {
            m_muted = muted;
            m_mute->setState(muted); // setState doesn't fire the listener
        }
    }

    ar::Config m_cfg;
    s32 m_volMin = 0, m_volMax = 15;
    s32 m_lastVolStep = -1;
    bool m_muted = false;
    u64 m_lastRefresh = 0;
    size_t m_switchIdx = std::size(SwitchTargets) - 1; // first press -> Speakers
    tsl::elm::ListItem *m_chItem = nullptr;
    u64 m_chMsgUntil = 0;
    tsl::elm::ListItem *m_btItem = nullptr;
    bool m_btPaired = ar::pairedBtAudioDevices() > 0; // offer the Bluetooth rule only if paired
    u64 m_btMsgUntil = 0;

    tsl::elm::ListItem *m_modeItem = nullptr, *m_activeItem = nullptr, *m_serviceItem = nullptr;
    tsl::elm::TrackBar *m_volume = nullptr;
    tsl::elm::ToggleListItem *m_mute = nullptr;
};

class AudioRouteOverlay : public tsl::Overlay {
public:
    void initServices() override {
        apmInitialize();
        audctlInitialize();
        pmshellInitialize();
    }
    void exitServices() override {
        pmshellExit();
        audctlExit();
        apmExit();
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<MainGui>();
    }
};

int main(int argc, char **argv) {
    return tsl::loop<AudioRouteOverlay>(argc, argv);
}
