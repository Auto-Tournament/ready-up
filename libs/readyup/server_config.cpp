#include "readyup/server_config.h"

#include "readyup/json_store.h"

#include <mutex>

namespace readyup::server_config {
namespace {

constexpr int kVersion = 1;

Values ReadValues(const json_store::Json* obj) {
  Values out;
  if (!obj || !obj->IsObject()) return out;
  for (const auto& [k, v] : obj->Members()) {
    if (!ValidKey(k)) continue;
    switch (v.type()) {
      case json_store::Json::Type::String: out[k] = v.AsString(); break;
      case json_store::Json::Type::Bool: out[k] = v.AsBool() ? "1" : "0"; break;
      case json_store::Json::Type::Int: out[k] = std::to_string(v.AsInt()); break;
      case json_store::Json::Type::Double: out[k] = v.Dump(); break;
      default: break;
    }
  }
  return out;
}

Doc Parse(const json_store::Json& j) {
  Doc d;
  d.settings = ReadValues(j.Find("settings"));
  if (const auto* p = j.Find("plugins"); p && p->IsObject()) {
    for (const auto& [name, v] : p->Members()) {
      if (!ValidPlugin(name)) continue;
      Values vals = ReadValues(&v);
      if (!vals.empty()) d.plugins[name] = std::move(vals);
    }
  }
  return d;
}

json_store::Json ToJson(const Values& v) {
  auto o = json_store::Json::Object();
  for (const auto& [k, val] : v) o[k] = val;
  return o;
}

json_store::Json ToJson(const Doc& d) {
  auto j = json_store::Json::Object();
  j["settings"] = ToJson(d.settings);
  auto p = json_store::Json::Object();
  for (const auto& [name, vals] : d.plugins) p[name] = ToJson(vals);
  j["plugins"] = std::move(p);
  return j;
}

Doc ReadFresh(const std::string& path) {
  json_store::Json j;
  std::string note;
  if (json_store::Load(path, kVersion, &j, &note) != json_store::LoadResult::Ok) return {};
  return Parse(j);
}

struct Cache {
  std::mutex mu;
  std::map<std::string, std::pair<long long, Doc>> byPath;
};

Cache& TheCache() {
  static Cache c;
  return c;
}

bool AllOf(const std::string& s, size_t max, bool dash) {
  if (s.empty() || s.size() > max) return false;
  for (unsigned char c : s) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || (dash && c == '-');
    if (!ok) return false;
  }
  return true;
}

}  // namespace

std::string PathFor(const std::string& csgoDir) {
  return csgoDir.empty() ? std::string() : csgoDir + "/readyup/config.json";
}

long long Stamp(const std::string& path) { return path.empty() ? 0 : json_store::MtimeNs(path); }

namespace {
// Must hold the cache lock.
const Doc& CachedLocked(Cache& c, const std::string& path) {
  const long long stamp = Stamp(path);
  auto it = c.byPath.find(path);
  if (it != c.byPath.end() && it->second.first == stamp) return it->second.second;
  auto& slot = c.byPath[path];
  slot = {stamp, stamp == 0 ? Doc{} : ReadFresh(path)};
  return slot.second;
}
}  // namespace

Doc Load(const std::string& path) {
  if (path.empty()) return {};
  auto& c = TheCache();
  std::lock_guard<std::mutex> lk(c.mu);
  return CachedLocked(c, path);
}

bool Get(const std::string& path, const std::string& plugin, const std::string& key, std::string* out) {
  if (path.empty()) return false;
  auto& c = TheCache();
  std::lock_guard<std::mutex> lk(c.mu);
  const Doc& d = CachedLocked(c, path);
  const Values* vals = &d.settings;
  if (!plugin.empty()) {
    const auto p = d.plugins.find(plugin);
    if (p == d.plugins.end()) return false;
    vals = &p->second;
  }
  const auto it = vals->find(key);
  if (it == vals->end()) return false;
  if (out) *out = it->second;
  return true;
}

bool Set(const std::string& path, const std::string& plugin, const std::string& key,
         const std::optional<std::string>& value, std::string* err) {
  if (path.empty()) {
    if (err) *err = "the server's csgo directory is unknown";
    return false;
  }
  if (!ValidKey(key) || (!plugin.empty() && !ValidPlugin(plugin))) {
    if (err) *err = "names are lowercase letters, digits and _";
    return false;
  }
  if (value && !ValidValue(*value)) {
    if (err) *err = "the value has control characters or is too long";
    return false;
  }
  const auto slash = path.find_last_of('/');
  if (slash != std::string::npos && !json_store::MakeDirs(path.substr(0, slash), err)) return false;
  json_store::FileLock lock(path);
  Doc d = ReadFresh(path);
  Values& vals = plugin.empty() ? d.settings : d.plugins[plugin];
  if (value) vals[key] = *value;
  else vals.erase(key);
  if (!plugin.empty() && vals.empty()) d.plugins.erase(plugin);
  // 0600: it may hold tokens and the fleet enroll key.
  if (!json_store::Save(path, ToJson(d), kVersion, err, 0600)) return false;
  auto& c = TheCache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.byPath[path] = {Stamp(path), std::move(d)};
  return true;
}

bool ValidKey(const std::string& key) { return AllOf(key, 64, false); }
bool ValidPlugin(const std::string& plugin) { return AllOf(plugin, 64, true); }

bool ValidValue(const std::string& value) {
  if (value.size() > 8192) return false;
  for (unsigned char c : value) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

}  // namespace readyup::server_config
