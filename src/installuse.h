#pragma once

#include <QFile>
#include <QRegularExpression>
#include <stdexcept>
#include <windows.h>

namespace ez {

inline QString installedProduct(const QString &applicationDir)
{
    QFile marker(applicationDir + "/installed-workspace.txt");
    if (!marker.exists())
        return {};
    if (!marker.open(QIODevice::ReadOnly) || marker.size() > 128)
        throw std::runtime_error(QStringLiteral("无法读取安装版的数据目录配置。").toStdString());
    const auto identifier = QString::fromLatin1(marker.readAll()).trimmed();
    static const QRegularExpression name("^EZ-GPT-SoVITS(?:-[A-Za-z0-9-]{1,60})?$");
    if (!name.match(identifier).hasMatch())
        throw std::runtime_error(QStringLiteral("安装版的数据目录配置无效。").toStdString());
    return identifier;
}

class InstallationUse {
public:
    explicit InstallationUse(const QString &product)
    {
        if (product.isEmpty())
            return;
        const auto active = QStringLiteral("Local\\") + product + "-in-use";
        handle_ = CreateMutexW(nullptr, FALSE, reinterpret_cast<LPCWSTR>(active.utf16()));
        if (!handle_)
            throw std::runtime_error(QStringLiteral("无法打开安装版的运行锁。").toStdString());
        const auto installing = QStringLiteral("Local\\") + product + "-updating";
        if (auto *update = OpenMutexW(SYNCHRONIZE, FALSE, reinterpret_cast<LPCWSTR>(installing.utf16()))) {
            CloseHandle(update);
            CloseHandle(handle_);
            throw std::runtime_error(QStringLiteral("工作台正在安装或升级，请稍后打开。").toStdString());
        }
    }

    ~InstallationUse()
    {
        if (handle_)
            CloseHandle(handle_);
    }

    InstallationUse(const InstallationUse &) = delete;
    InstallationUse &operator=(const InstallationUse &) = delete;

private:
    HANDLE handle_ = nullptr;
};

}
