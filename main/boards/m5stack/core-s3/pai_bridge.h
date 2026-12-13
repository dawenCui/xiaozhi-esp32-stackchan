#ifndef _PAI_BRIDGE_H_
#define _PAI_BRIDGE_H_

namespace pai_bridge {

// 注册 self.pai.* 设备端 MCP 工具（ask/results/status/stop），经 HTTP 转发到
// Mac 上的 pi-xiaozhi-mcp（PAI_BRIDGE_URL）。回调在主任务同步执行，只做局域网短请求。
void RegisterMcpTools();

}  // namespace pai_bridge

#endif  // _PAI_BRIDGE_H_
