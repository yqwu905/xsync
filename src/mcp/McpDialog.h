#pragma once

class QWidget;

namespace xsync {

class McpServer;
void showMcpDialog(McpServer& server, QWidget* parent);

}  // namespace xsync
