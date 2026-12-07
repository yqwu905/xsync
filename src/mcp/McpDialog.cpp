#include "mcp/McpDialog.h"

#include "mcp/McpServer.h"

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDir>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTextBrowser>
#include <QVBoxLayout>

namespace xsync {

void showMcpDialog(McpServer& server, QWidget* parent) {
    const auto tr = [](const char* text) { return QCoreApplication::translate("xsync", text); };
    QDialog dialog(parent);
    dialog.setObjectName(QStringLiteral("mcpDialog"));
    dialog.setWindowTitle(tr("Agent / MCP"));
    dialog.resize(720, 530);

    auto* layout = new QVBoxLayout(&dialog);
    auto* status = new QLabel(&dialog);
    auto* toggle = new QPushButton(&dialog);
    toggle->setObjectName(QStringLiteral("mcpToggle"));
    auto* copyConfig = new QPushButton(tr("Copy client configuration"), &dialog);
    copyConfig->setObjectName(QStringLiteral("mcpCopyConfig"));
    auto* copyGuide = new QPushButton(tr("Copy guide"), &dialog);
    copyGuide->setObjectName(QStringLiteral("mcpCopyGuide"));
    auto* toolbar = new QHBoxLayout;
    toolbar->addWidget(status, 1);
    toolbar->addWidget(toggle);
    toolbar->addWidget(copyConfig);
    toolbar->addWidget(copyGuide);
    layout->addLayout(toolbar);

    auto* guide = new QTextBrowser(&dialog);
    const auto markdown = mcpGuide();
    guide->setMarkdown(markdown);
    guide->setOpenLinks(false);
    layout->addWidget(guide, 1);

    auto* feedback = new QLabel(&dialog);
    feedback->setAccessibleName(tr("MCP setup feedback"));
    layout->addWidget(feedback);
    auto* close = new QPushButton(tr("Close"), &dialog);
    close->setDefault(true);
    layout->addWidget(close, 0, Qt::AlignRight);

    const auto refresh = [&]() {
        const bool running = server.isListening();
        status->setText(running ? tr("Service running") : tr("Service stopped"));
        toggle->setText(running ? tr("Stop service") : tr("Start service"));
    };
    refresh();
    QObject::connect(toggle, &QPushButton::clicked, &dialog, [&]() {
        if (server.isListening()) {
            server.stop();
        } else if (!server.listen()) {
            QMessageBox::warning(&dialog, tr("Could not start MCP"), server.errorString());
        }
        refresh();
    });
    QObject::connect(copyConfig, &QPushButton::clicked, &dialog, [&]() {
        const auto command = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        const QJsonObject entry{{"command", command}, {"args", QJsonArray{"--mcp"}}};
        const QJsonObject config{{"mcpServers", QJsonObject{{"xsync", entry}}}};
        QApplication::clipboard()->setText(QString::fromUtf8(QJsonDocument(config).toJson()));
        feedback->setText(tr("Client configuration copied."));
    });
    QObject::connect(copyGuide, &QPushButton::clicked, &dialog, [&]() {
        QApplication::clipboard()->setText(markdown);
        feedback->setText(tr("Guide copied."));
    });
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
    dialog.exec();
}

}  // namespace xsync
