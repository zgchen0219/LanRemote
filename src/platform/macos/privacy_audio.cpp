#include "platform/macos/privacy_audio.hpp"
#include "core/privacy_watchdog.hpp"

#include <AudioToolbox/AudioHardwareService.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <nlohmann/json.hpp>
#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace lanremote::macos {
namespace {

using Json = nlohmann::json;
constexpr auto systemObject = kAudioObjectSystemObject;
constexpr auto mainElement = kAudioObjectPropertyElementMain;
constexpr AudioObjectPropertySelector virtualMainVolume = kAudioHardwareServiceDeviceProperty_VirtualMainVolume;

template<typename T>
bool readProperty(AudioObjectID device, AudioObjectPropertyAddress property, T& value) {
    UInt32 size = sizeof(value);
    return AudioObjectGetPropertyData(device, &property, 0, nullptr, &size, &value) == noErr;
}

template<typename T>
bool writeProperty(AudioObjectID device, AudioObjectPropertyAddress property, T value) {
    return AudioObjectSetPropertyData(device, &property, 0, nullptr, sizeof(value), &value) == noErr;
}

template<typename T>
bool writable(AudioObjectID device, AudioObjectPropertyAddress property, T& value) {
    Boolean settable{};
    return AudioObjectIsPropertySettable(device, &property, &settable) == noErr && settable &&
           readProperty(device, property, value);
}

AudioObjectID deviceWithUid(const std::string& uid) {
    auto key = CFStringCreateWithCString(nullptr, uid.c_str(), kCFStringEncodingUTF8);
    if (!key) return kAudioObjectUnknown;
    AudioObjectPropertyAddress address{kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, mainElement};
    AudioObjectID device{kAudioObjectUnknown};
    UInt32 size = sizeof(device);
    const auto status = AudioObjectGetPropertyData(systemObject, &address, sizeof(key), &key, &size, &device);
    CFRelease(key);
    return status == noErr ? device : kAudioObjectUnknown;
}

bool applyAudio(const Json& snapshot, bool mute) {
    if (snapshot.is_null()) return true;
    if (!snapshot.is_object()) return false;
    const auto device = deviceWithUid(snapshot.at("device_uid").get<std::string>());
    if (device == kAudioObjectUnknown) return false;
    bool ok = true;
    for (const auto& entry : snapshot.at("properties")) {
        const auto channel = entry.at("channel").get<UInt32>();
        const auto mode = entry.at("mode").get<std::string>();
        if (mode == "mute") {
            const auto original = entry.at("original").get<bool>();
            const AudioObjectPropertyAddress address{kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, channel};
            ok = writeProperty(device, address, static_cast<UInt32>(privacyMuteTarget(original, mute))) && ok;
        } else {
            const auto original = entry.at("original").get<Float32>();
            const auto selector = mode == "virtual-volume"
                ? virtualMainVolume : kAudioDevicePropertyVolumeScalar;
            const AudioObjectPropertyAddress address{selector, kAudioDevicePropertyScopeOutput, channel};
            ok = writeProperty(device, address, mute ? 0.0f : original) && ok;
        }
    }
    return ok;
}

} // namespace

nlohmann::json snapshotAudio() {
    AudioObjectID device{kAudioObjectUnknown};
    if (!readProperty(systemObject, {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, mainElement},
                      device) || device == kAudioObjectUnknown) return {};
    CFStringRef uid{};
    if (!readProperty(device, {kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, mainElement}, uid) || !uid) return {};
    std::array<char, 1024> key{};
    const bool valid = CFStringGetCString(uid, key.data(), key.size(), kCFStringEncodingUTF8);
    CFRelease(uid);
    if (!valid) return {};

    auto properties = Json::array();
    const auto addMute = [&](UInt32 ch) {
        UInt32 value{};
        if (!writable(device, {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, ch}, value)) return false;
        properties.push_back({{"mode", "mute"}, {"channel", ch}, {"original", value != 0}});
        return true;
    };
    const auto addVolume = [&](AudioObjectPropertySelector selector, const char* mode, UInt32 ch) {
        Float32 value{};
        if (!writable(device, {selector, kAudioDevicePropertyScopeOutput, ch}, value)) return false;
        properties.push_back({{"mode", mode}, {"channel", ch}, {"original", value}});
        return true;
    };

    if (!addMute(mainElement)) {
        const AudioObjectPropertyAddress streams{kAudioDevicePropertyStreamConfiguration, kAudioDevicePropertyScopeOutput, mainElement};
        UInt32 bytes{};
        UInt32 channels{};
        if (AudioObjectGetPropertyDataSize(device, &streams, 0, nullptr, &bytes) == noErr && bytes >= sizeof(AudioBufferList)) {
            std::vector<std::max_align_t> storage((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
            auto* buffers = reinterpret_cast<AudioBufferList*>(storage.data());
            if (AudioObjectGetPropertyData(device, &streams, 0, nullptr, &bytes, buffers) == noErr) {
                for (UInt32 i = 0; i < buffers->mNumberBuffers; ++i) channels += buffers->mBuffers[i].mNumberChannels;
            }
        }
        for (UInt32 ch = 1; ch <= channels; ++ch) addMute(ch);
        if (properties.empty() || properties.size() != channels) {
            properties.clear();
            if (!addVolume(virtualMainVolume, "virtual-volume", mainElement) &&
                !addVolume(kAudioDevicePropertyVolumeScalar, "volume", mainElement)) {
                for (UInt32 ch = 1; ch <= channels; ++ch) addVolume(kAudioDevicePropertyVolumeScalar, "volume", ch);
                if (properties.size() != channels) properties.clear();
            }
        }
    }
    if (properties.empty()) return {};
    return {{"device_uid", key.data()}, {"properties", std::move(properties)}};
}

bool muteSnapshotAudio(const nlohmann::json& snapshot) { return applyAudio(snapshot, true); }
bool restoreSnapshotAudio(const nlohmann::json& snapshot) { return applyAudio(snapshot, false); }
} // namespace lanremote::macos

bool lanremote::restorePrivacySnapshot(const nlohmann::json& snapshot) {
    if (snapshot.value("platform", "") != "macos") return false;
    bool restored = true;
    for (const auto& device : snapshot.at("audio")) restored = macos::restoreSnapshotAudio(device) && restored;
    return restored;
}
