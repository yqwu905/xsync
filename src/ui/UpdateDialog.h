#pragma once

#include <QByteArray>
#include <QStringList>
#include <QTemporaryDir>
#include <functional>
#include <memory>

class QDialog;
class QWidget;

namespace xsync {

class TransferManager;

struct PreparedUpdate {
    std::unique_ptr<QTemporaryDir> directory;
    QString filePath;
    QStringList arguments;
    QByteArray expectedDigest;

    bool startInstaller();
};

QDialog* showUpdateDialog(TransferManager& transfers, QWidget* parent,
                          std::function<void(PreparedUpdate)> onReady);

}  // namespace xsync
