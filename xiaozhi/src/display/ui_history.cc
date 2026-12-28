#include "display/display_model.h"

#include <cJSON.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace zhi {
namespace display {
namespace {
bool EnsureDirectory(const std::string& path) {
    if (path.empty()) return false;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') continue;
        const std::string parent = path.substr(0, i);
        if (mkdir(parent.c_str(), 0700) != 0 && errno != EEXIST) return false;
    }
    return true;
}

bool WriteAtomic(const std::string& path, const std::string& data) {
    const std::string tmp = path + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count = write(fd, data.data() + offset, data.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<size_t>(count);
    }
    bool ok = offset == data.size() && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (ok) ok = rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    if (ok) {
        const int directory = open(path.substr(0, path.find_last_of('/')).c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory >= 0) {
            fsync(directory);
            close(directory);
        }
    }
    return ok;
}

std::string String(const cJSON* root, const char* name) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsString(value) && value->valuestring ? value->valuestring : "";
}
}  // namespace

bool DisplayModel::InitializeStorage(const std::string& directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!EnsureDirectory(directory + "/photos")) return false;
    storage_dir_ = directory;
    std::ifstream input(directory + "/ui-history.json", std::ios::binary | std::ios::ate);
    if (!input) return true;
    const auto size = input.tellg();
    if (size < 0 || size > 1024 * 1024) return false;
    std::string data(static_cast<size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(data.data(), size)) return false;
    cJSON* root = cJSON_Parse(data.c_str());
    if (!root) return false;
    snapshot_.theme = String(root, "theme") == "light" ? UiTheme::kLight : UiTheme::kDark;
    const cJSON* item = nullptr;
    snapshot_.chat_history.clear();
    current_chat_session_id_.clear();
    chat_session_open_ = false;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(root, "chat")) {
        const std::string role = String(item, "role");
        const std::string text = String(item, "text");
        std::string session_id = String(item, "session");
        if (session_id.empty()) session_id = String(item, "session_id");
        if (session_id.empty()) session_id = "legacy";
        if (session_id.size() > 96 || session_id.find('/') != std::string::npos ||
            session_id.find("..") != std::string::npos)
            session_id = "legacy";
        if ((role == "user" || role == "assistant") && !text.empty() && text.size() <= 4096) {
            snapshot_.chat_history.push_back({role, text, String(item, "time"), session_id});
            current_chat_session_id_ = session_id;
        }
    }
    if (snapshot_.chat_history.size() > 100)
        snapshot_.chat_history.erase(snapshot_.chat_history.begin(),
                                     snapshot_.chat_history.end() - 100);
    ++snapshot_.chat_revision;
    snapshot_.photo_history.clear();
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(root, "photos")) {
        const std::string file = String(item, "file");
        if (file.rfind("photo-", 0) != 0 || file.find('/') != std::string::npos ||
            file.find("..") != std::string::npos)
            continue;
        const std::string path = storage_dir_ + "/photos/" + file;
        struct stat st {};
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        std::string result = String(item, "result");
        if (result == "等待上传") result = "未完成上传";
        snapshot_.photo_history.push_back(
            {String(item, "label"), path, 0, static_cast<size_t>(st.st_size), result});
    }
    if (snapshot_.photo_history.size() > 12)
        snapshot_.photo_history.erase(snapshot_.photo_history.begin(),
                                      snapshot_.photo_history.end() - 12);
    ++snapshot_.photo_revision;
    ++snapshot_.storage_revision;
    cJSON_Delete(root);
    TouchLocked();
    return true;
}

bool DisplayModel::SaveHistoryLocked() {
    if (storage_dir_.empty()) return false;
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "theme", snapshot_.theme == UiTheme::kLight ? "light" : "dark");
    cJSON* chat = cJSON_AddArrayToObject(root, "chat");
    for (const auto& record : snapshot_.chat_history) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "role", record.role.c_str());
        cJSON_AddStringToObject(item, "text", record.text.c_str());
        cJSON_AddStringToObject(item, "time", record.time.c_str());
        cJSON_AddStringToObject(item, "session", record.session_id.empty() ? "legacy"
                                                                             : record.session_id.c_str());
        cJSON_AddItemToArray(chat, item);
    }
    cJSON* photos = cJSON_AddArrayToObject(root, "photos");
    for (const auto& photo : snapshot_.photo_history) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "file",
                                photo.path.substr(photo.path.find_last_of('/') + 1).c_str());
        cJSON_AddStringToObject(item, "label", photo.label.c_str());
        cJSON_AddStringToObject(item, "result", photo.result.c_str());
        cJSON_AddItemToArray(photos, item);
    }
    char* raw = cJSON_PrintUnformatted(root);
    const bool ok = raw && WriteAtomic(storage_dir_ + "/ui-history.json", raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    if (ok) ++snapshot_.storage_revision;
    return ok;
}

StorageStats DisplayModel::StorageStatsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StorageStats stats;
    stats.chat_records = snapshot_.chat_history.size();
    stats.photo_count = snapshot_.photo_history.size();
    for (const auto& record : snapshot_.chat_history) {
        stats.chat_bytes += record.role.size() + record.text.size() + record.time.size() +
                            record.session_id.size();
    }
    for (const auto& photo : snapshot_.photo_history) {
        stats.photo_bytes += photo.bytes;
    }
    if (!storage_dir_.empty()) {
        struct stat st {};
        if (stat((storage_dir_ + "/ui-history.json").c_str(), &st) == 0 && S_ISREG(st.st_mode))
            stats.index_bytes = static_cast<size_t>(st.st_size);
    }
    return stats;
}

bool DisplayModel::ClearChatHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.chat_history.empty()) return true;
    const auto previous = snapshot_.chat_history;
    const std::string previous_session = current_chat_session_id_;
    const bool previous_open = chat_session_open_;
    snapshot_.chat_history.clear();
    current_chat_session_id_.clear();
    chat_session_open_ = false;
    if (!SaveHistoryLocked()) {
        snapshot_.chat_history = previous;
        current_chat_session_id_ = previous_session;
        chat_session_open_ = previous_open;
        return false;
    }
    ++snapshot_.chat_revision;
    TouchLocked();
    return true;
}

bool DisplayModel::ClearPhotoHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.photo_history.empty()) return true;
    const auto previous = snapshot_.photo_history;
    const std::string previous_path = snapshot_.photo_path;
    snapshot_.photo_history.clear();
    snapshot_.photo_path.clear();
    if (!SaveHistoryLocked()) {
        snapshot_.photo_history = previous;
        snapshot_.photo_path = previous_path;
        return false;
    }
    bool removed = true;
    for (const auto& photo : previous) {
        if (!photo.path.empty() && unlink(photo.path.c_str()) != 0 && errno != ENOENT)
            removed = false;
    }
    ++snapshot_.photo_revision;
    TouchLocked();
    return removed;
}

bool DisplayModel::ClearAllHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.chat_history.empty() && snapshot_.photo_history.empty()) return true;
    const auto previous_chat = snapshot_.chat_history;
    const auto previous_photos = snapshot_.photo_history;
    const std::string previous_path = snapshot_.photo_path;
    const std::string previous_session = current_chat_session_id_;
    const bool previous_open = chat_session_open_;
    snapshot_.chat_history.clear();
    snapshot_.photo_history.clear();
    snapshot_.photo_path.clear();
    current_chat_session_id_.clear();
    chat_session_open_ = false;
    if (!SaveHistoryLocked()) {
        snapshot_.chat_history = previous_chat;
        snapshot_.photo_history = previous_photos;
        snapshot_.photo_path = previous_path;
        current_chat_session_id_ = previous_session;
        chat_session_open_ = previous_open;
        return false;
    }
    bool removed = true;
    for (const auto& photo : previous_photos) {
        if (!photo.path.empty() && unlink(photo.path.c_str()) != 0 && errno != ENOENT)
            removed = false;
    }
    ++snapshot_.chat_revision;
    ++snapshot_.photo_revision;
    TouchLocked();
    return removed;
}

std::string DisplayModel::StorePhoto(const std::string& image, const std::string& mime,
                                     const std::string& question) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (storage_dir_.empty() || image.empty()) return {};
    const auto now = std::chrono::system_clock::now();
    const auto stamp =
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    const std::string path = storage_dir_ + "/photos/photo-" + std::to_string(stamp) +
                             (mime == "image/jpeg" ? ".jpg" : ".ppm");
    if (!WriteAtomic(path, image)) return {};
    std::time_t time = std::chrono::system_clock::to_time_t(now) + 8 * 60 * 60;
    std::tm date{};
    gmtime_r(&time, &date);
    char label[32];
    std::strftime(label, sizeof(label), "%m-%d %H:%M:%S", &date);
    const auto previous = snapshot_.photo_history;
    snapshot_.photo_history.push_back(
        {label, path, static_cast<uint64_t>(stamp / 1000), image.size(), "等待上传"});
    std::string removed;
    if (snapshot_.photo_history.size() > 12) {
        removed = snapshot_.photo_history.front().path;
        snapshot_.photo_history.erase(snapshot_.photo_history.begin());
    }
    if (!SaveHistoryLocked()) {
        snapshot_.photo_history = previous;
        unlink(path.c_str());
        return {};
    }
    if (!removed.empty()) unlink(removed.c_str());
    snapshot_.photo_path = path;
    ++snapshot_.photo_revision;
    TouchLocked();
    (void)question;
    return path;
}
}  // namespace display
}  // namespace zhi
