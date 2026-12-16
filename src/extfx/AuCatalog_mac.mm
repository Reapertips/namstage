#include "extfx/AuBackend.h"

#import <AudioToolbox/AudioToolbox.h>
#import <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>

namespace rt_amp::extfx {
namespace {

std::string fourcc_to_string(OSType code) {
  char buf[5]{};
  buf[0] = static_cast<char>((code >> 24) & 0xFF);
  buf[1] = static_cast<char>((code >> 16) & 0xFF);
  buf[2] = static_cast<char>((code >> 8) & 0xFF);
  buf[3] = static_cast<char>(code & 0xFF);
  for (int i = 0; i < 4; ++i) {
    unsigned char uc = static_cast<unsigned char>(buf[i]);
    if (uc < 0x20u || uc > 0x7Eu) {
      char hex[12]{};
      std::snprintf(hex, sizeof(hex), "%08X", static_cast<unsigned int>(code));
      return std::string(hex);
    }
  }
  return std::string(buf, 4);
}

std::string cfstring_to_utf8(CFStringRef s) {
  if (!s) return {};
  NSString* ns = (__bridge NSString*)s;
  const char* utf8 = [ns UTF8String];
  return utf8 ? std::string(utf8) : std::string();
}

void split_vendor_and_name(const std::string& combined, std::string& out_vendor,
                           std::string& out_name) {
  const size_t sep = combined.find(": ");
  if (sep != std::string::npos) {
    out_vendor = combined.substr(0, sep);
    out_name = combined.substr(sep + 2);
  } else {
    out_vendor.clear();
    out_name = combined;
  }
}

void scan_au_type(OSType component_type, const char* subcat,
                  std::unordered_set<std::string>& seen_uids,
                  std::vector<ExternalPluginEntry>& out) {
  AudioComponentDescription search{};
  search.componentType = component_type;
  search.componentSubType = 0;
  search.componentManufacturer = 0;
  search.componentFlags = 0;
  search.componentFlagsMask = 0;

  AudioComponent comp = nullptr;
  while ((comp = AudioComponentFindNext(comp, &search)) != nullptr) {
    AudioComponentDescription desc{};
    if (AudioComponentGetDescription(comp, &desc) != noErr) continue;

    const std::string uid = fourcc_to_string(desc.componentType) + ":" +
                            fourcc_to_string(desc.componentSubType) + ":" +
                            fourcc_to_string(desc.componentManufacturer);
    if (!seen_uids.insert(uid).second) continue;

    CFStringRef cf_name = nullptr;
    std::string vendor;
    std::string name;
    if (AudioComponentCopyName(comp, &cf_name) == noErr && cf_name) {
      split_vendor_and_name(cfstring_to_utf8(cf_name), vendor, name);
      CFRelease(cf_name);
    }
    if (name.empty()) continue;
    if (is_self_plugin(name, uid, uid)) continue;

    UInt32 ver = 0;
    char vbuf[32]{};
    if (AudioComponentGetVersion(comp, &ver) == noErr) {
      std::snprintf(vbuf, sizeof(vbuf), "%u.%u.%u", static_cast<unsigned>((ver >> 16) & 0xFFFFu),
                    static_cast<unsigned>((ver >> 8) & 0xFFu), static_cast<unsigned>(ver & 0xFFu));
    }

    ExternalPluginEntry e{};
    e.format = ExternalPluginFormat::kAu;
    e.name = std::move(name);
    e.vendor = vendor.empty() ? "Apple" : std::move(vendor);
    e.uid = uid;
    e.path = uid;
    e.sub_categories = subcat;
    e.version = vbuf;
    e.mtime = 0;
    out.push_back(std::move(e));
  }
}

}  // namespace

std::vector<ExternalPluginEntry> enumerate_macos_audio_units() {
  std::vector<ExternalPluginEntry> out;
  std::unordered_set<std::string> seen;
  scan_au_type(kAudioUnitType_Effect, "Fx", seen, out);
  scan_au_type(kAudioUnitType_MusicEffect, "Fx|MusicEffect", seen, out);
  std::sort(out.begin(), out.end(),
            [](const ExternalPluginEntry& a, const ExternalPluginEntry& b) {
              std::string al = a.name;
              std::string bl = b.name;
              for (char& c : al) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
              for (char& c : bl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
              return al < bl;
            });
  return out;
}

}  // namespace rt_amp::extfx
