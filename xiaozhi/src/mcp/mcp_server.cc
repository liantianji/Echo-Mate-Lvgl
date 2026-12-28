#include "mcp/mcp_server.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <map>

#include <cJSON.h>

#include "hal/hal_log.h"

#define TAG "mcp"

namespace zhi {
namespace mcp {

namespace {

const char* ArgTypeName(ArgType t) {
    switch (t) {
        case ArgType::kString: return "string";
        case ArgType::kInteger: return "integer";
        case ArgType::kBoolean: return "boolean";
    }
    return "string";
}

// 保存 JSON-RPC id 的原始 JSON，回包时保留数字/字符串类型。
bool JsonRpcId(const cJSON* json, std::string* out) {
    const cJSON* id = cJSON_GetObjectItem(json, "id");
    if (!cJSON_IsNumber(id) && !cJSON_IsString(id)) return false;
    char* raw = cJSON_PrintUnformatted(id);
    if (!raw) return false;
    *out = raw;
    cJSON_free(raw);
    return true;
}

bool IsJsonInteger(const cJSON* value) {
    if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble)) return false;
    if (std::floor(value->valuedouble) != value->valuedouble) return false;
    return value->valuedouble >= static_cast<double>(std::numeric_limits<int>::lowest()) &&
           value->valuedouble <= static_cast<double>(std::numeric_limits<int>::max());
}

std::string StringOr(const cJSON* o, const char* key, const std::string& def) {
    const cJSON* v = o ? cJSON_GetObjectItem(o, key) : nullptr;
    if (cJSON_IsString(v)) return std::string(v->valuestring);
    return def;
}

}  // namespace

std::string McpServer::Tool::ToJson() const {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "name", name.c_str());
    cJSON_AddStringToObject(json, "description", description.c_str());

    cJSON* schema = cJSON_CreateObject();
    cJSON_AddStringToObject(schema, "type", "object");
    cJSON* props = cJSON_CreateObject();
    cJSON* required = cJSON_CreateArray();
    for (const auto& a : args) {
        cJSON* p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "type", ArgTypeName(a.type));
        cJSON_AddItemToObject(props, a.name.c_str(), p);
        if (a.required) cJSON_AddItemToArray(required, cJSON_CreateString(a.name.c_str()));
    }
    cJSON_AddItemToObject(schema, "properties", props);
    cJSON_AddItemToObject(schema, "required", required);
    cJSON_AddItemToObject(json, "inputSchema", schema);

    char* s = cJSON_PrintUnformatted(json);
    std::string out = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(json);
    return out;
}

void McpServer::RegisterTool(const std::string& name, const std::string& description,
                             const std::vector<McpArg>& args, Callback cb) {
    std::lock_guard<std::mutex> lock(tools_mutex_);
    for (auto it = tools_.begin(); it != tools_.end(); ++it) {
        if (it->name == name) {
            it->args = args;
            it->description = description;
            it->cb = std::move(cb);
            return;
        }
    }
    Tool t;
    t.name = name;
    t.description = description;
    t.args = args;
    t.cb = std::move(cb);
    tools_.push_back(std::move(t));
    ZI_LOGI(TAG, "已注册工具：%s", name.c_str());
}

bool McpServer::UnregisterTool(const std::string& name) {
    std::lock_guard<std::mutex> lock(tools_mutex_);
    for (auto it = tools_.begin(); it != tools_.end(); ++it) {
        if (it->name == name) {
            tools_.erase(it);
            ZI_LOGI(TAG, "已移除工具：%s", name.c_str());
            return true;
        }
    }
    return false;
}

bool McpServer::HasTool(const std::string& name) const {
    Tool tool;
    return FindTool(name, &tool);
}

bool McpServer::FindTool(const std::string& name, Tool* out) const {
    if (!out) return false;
    std::lock_guard<std::mutex> lock(tools_mutex_);
    for (const auto& t : tools_) {
        if (t.name == name) {
            *out = t;
            return true;
        }
    }
    return false;
}

std::string McpServer::ToolsListJson() {
    std::lock_guard<std::mutex> lock(tools_mutex_);
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    for (const auto& t : tools_) {
        cJSON* item = cJSON_Parse(t.ToJson().c_str());
        if (item) cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(root, "tools", arr);
    char* s = cJSON_PrintUnformatted(root);
    std::string out = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

void McpServer::ReplyResult(const std::string& id, const std::string& result) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON* id_json = cJSON_Parse(id.c_str());
    cJSON* result_json = cJSON_Parse(result.c_str());
    cJSON_AddItemToObject(root, "id", id_json ? id_json : cJSON_CreateNull());
    cJSON_AddItemToObject(root, "result", result_json ? result_json : cJSON_CreateString(result.c_str()));
    char* raw = cJSON_PrintUnformatted(root);
    if (raw && sender_) sender_(raw);
    else if (!sender_) ZI_LOGW(TAG, "未设置 MCP 发送器，丢弃响应");
    cJSON_free(raw);
    cJSON_Delete(root);
}

void McpServer::ReplyError(const std::string& id, const std::string& message, int code) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON* id_json = cJSON_Parse(id.c_str());
    cJSON_AddItemToObject(root, "id", id_json ? id_json : cJSON_CreateNull());
    cJSON* error = cJSON_CreateObject();
    cJSON_AddNumberToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message.c_str());
    cJSON_AddItemToObject(root, "error", error);
    char* raw = cJSON_PrintUnformatted(root);
    if (raw && sender_) sender_(raw);
    else if (!sender_) ZI_LOGW(TAG, "未设置 MCP 发送器，丢弃错误响应");
    cJSON_free(raw);
    cJSON_Delete(root);
}

void McpServer::HandleInitialize(const std::string& id, const cJSON* params) {
    // 记录服务器下发的视觉能力(拍照上传地址)
    vision_url_.clear();
    vision_token_.clear();
    const cJSON* caps = params ? cJSON_GetObjectItem(params, "capabilities") : nullptr;
    const cJSON* vision = cJSON_IsObject(caps) ? cJSON_GetObjectItem(caps, "vision") : nullptr;
    if (cJSON_IsObject(vision)) {
        std::string u = StringOr(vision, "url", "");
        if (!u.empty()) { vision_url_ = u; vision_token_ = StringOr(vision, "token", ""); }
    }
    ReplyResult(id, "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},"
                    "\"serverInfo\":{\"name\":\"ZhiBot\",\"version\":\"0.2\"}}");
}

void McpServer::HandleToolsList(const std::string& id) { ReplyResult(id, ToolsListJson()); }

void McpServer::HandleToolsCall(const std::string& id, const cJSON* params) {
    std::string name = StringOr(params, "name", "");
    if (name.empty()) { ReplyError(id, "缺少工具名称", -32602); return; }

    Tool tool;
    if (!FindTool(name, &tool)) { ReplyError(id, "未知工具：" + name, -32602); return; }

    cJSON* args = params ? cJSON_GetObjectItem(params, "arguments") : nullptr;
    if (args && !cJSON_IsObject(args)) { ReplyError(id, "参数无效", -32602); return; }

    // 校验必需参数
    for (const auto& a : tool.args) {
        if (!a.required) continue;
        const cJSON* v = args ? cJSON_GetObjectItem(args, a.name.c_str()) : nullptr;
        bool ok = false;
        if (a.type == ArgType::kString) ok = cJSON_IsString(v);
        else if (a.type == ArgType::kInteger) ok = IsJsonInteger(v);
        else if (a.type == ArgType::kBoolean) ok = cJSON_IsBool(v);
        if (!ok) { ReplyError(id, "缺少有效参数：" + a.name, -32602); return; }
    }

    std::string result;
    try {
        result = tool.cb(args);
    } catch (const std::exception& e) {
        ReplyError(id, e.what(), -32000);
        return;
    }
    ReplyResult(id, result);
}

void McpServer::RejectJsonRpc(const std::string& payload, const std::string& message) {
    cJSON* json = cJSON_Parse(payload.c_str());
    if (!json) return;
    std::string id;
    if (JsonRpcId(json, &id)) ReplyError(id, message, -32000);
    cJSON_Delete(json);
}

void McpServer::HandleJsonRpc(const std::string& payload) {
    ZI_LOGD(TAG, "JSON-RPC：%s", payload.c_str());
    cJSON* json = cJSON_Parse(payload.c_str());
    if (!json) {
        ZI_LOGE(TAG, "JSON-RPC 载荷无效");
        return;
    }

    const cJSON* version = cJSON_GetObjectItem(json, "jsonrpc");
    const cJSON* method_item = cJSON_GetObjectItem(json, "method");
    std::string method = cJSON_IsString(method_item) ? method_item->valuestring : "";
    std::string id;
    bool has_id = JsonRpcId(json, &id);
    if (!cJSON_IsString(version) || strcmp(version->valuestring, "2.0") != 0 || method.empty()) {
        ZI_LOGE(TAG, "JSON-RPC 请求无效");
        if (has_id) ReplyError(id, "请求无效", -32600);
        cJSON_Delete(json);
        return;
    }
    // JSON-RPC 中没有 id 的请求就是通知，无需回复。
    if (!has_id) {
        cJSON_Delete(json);
        return;
    }

    const cJSON* params = cJSON_GetObjectItem(json, "params");
    if (params && !cJSON_IsObject(params)) {
        ReplyError(id, "参数无效", -32602);
        cJSON_Delete(json);
        return;
    }

    if (method == "initialize") {
        HandleInitialize(id, params);
    } else if (method == "tools/list") {
        HandleToolsList(id);
    } else if (method == "tools/call") {
        HandleToolsCall(id, params);
    } else {
        ReplyError(id, "方法尚未实现：" + method, -32601);
    }

    cJSON_Delete(json);
}

}  // namespace mcp
}  // namespace zhi
