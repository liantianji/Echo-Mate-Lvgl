#ifndef ZHI_EYE_MCP_MCP_SERVER_H
#define ZHI_EYE_MCP_MCP_SERVER_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct cJSON;

namespace zhi {
namespace mcp {

enum class ArgType { kString, kInteger, kBoolean };

// 工具参数描述
struct McpArg {
    std::string name;
    ArgType type = ArgType::kString;
    bool required = true;
};

// 小智（MCP 服务端）：把设备能力注册为工具，暴露给云端 AI（LLM）。
// 承载在 WebSocket 的 {"type":"mcp","payload":<JSON-RPC 2.0>} 消息中。
// 参考 xiaozhi-esp32 的 main/mcp_server.cc，支持 JSON-RPC 2.0 的
// initialize/tools/list/tools/call 方法。
class McpServer {
public:
    using Callback = std::function<std::string(const cJSON* args)>;  // 返回 JSON 结果串
    using Sender = std::function<void(const std::string& replyPayload)>;

    McpServer() = default;

    // 设置回包发送函数（通常连接 XiaozhiProtocol::SendMcpMessage）。
    void SetSender(Sender s) { sender_ = std::move(s); }

    // 注册一个工具(能力)。同名重复注册会覆盖。
    void RegisterTool(const std::string& name, const std::string& description,
                      const std::vector<McpArg>& args, Callback cb);
    // 删除运行时已关闭能力的工具。
    bool UnregisterTool(const std::string& name);

    // 处理一条从服务器收到的工具调用（JSON-RPC payload）。
    void HandleJsonRpc(const std::string& payload);
    // 队列/执行器拒绝请求时，按 JSON-RPC id 回错误。
    void RejectJsonRpc(const std::string& payload, const std::string& message);

    // tools/list 的结果 JSON。
    std::string ToolsListJson();

    bool HasTool(const std::string& name) const;

    // 服务器在 initialize 中下发的视觉服务地址（用于拍照上传）。
    const std::string& vision_url() const { return vision_url_; }
    const std::string& vision_token() const { return vision_token_; }

private:
    struct Tool {
        std::string name;
        std::string description;
        std::vector<McpArg> args;
        Callback cb;
        std::string ToJson() const;
    };

    bool FindTool(const std::string& name, Tool* out) const;

    void ReplyResult(const std::string& id, const std::string& result);
    void ReplyError(const std::string& id, const std::string& message, int code = -32600);
    void HandleInitialize(const std::string& id, const cJSON* params);
    void HandleToolsList(const std::string& id);
    void HandleToolsCall(const std::string& id, const cJSON* params);

    mutable std::mutex tools_mutex_;
    std::vector<Tool> tools_;
    Sender sender_;
    // 服务器在 initialize 能力中下发的视觉服务地址（用于拍照上传）。
    std::string vision_url_;
    std::string vision_token_;
};

}  // namespace mcp
}  // namespace zhi

#endif  // ZHI_EYE_MCP_MCP_SERVER_H
