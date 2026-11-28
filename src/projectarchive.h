#pragma once

#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <atomic>

namespace ez {

struct ProjectArchivePlan {
    QJsonObject manifest;
    QMap<QString, QString> sources;
    QSet<QString> inputPaths;
};

struct ProjectArchivePreview {
    QString name;
    QMap<QString, int> counts;
    QStringList missing;
    qint64 archiveBytes = 0;
    qint64 restoreBytes = 0;
    QByteArray manifestDigest;
};

ProjectArchivePlan planProjectArchive(const QString &root, const QJsonObject &project, bool includeOutputs, bool includeTraining,
                                     const std::atomic_bool &cancel);
ProjectArchivePreview projectArchivePreview(const ProjectArchivePlan &plan);
ProjectArchivePreview inspectProjectArchive(const QString &path);
void writeProjectArchive(const QString &path, const ProjectArchivePlan &plan, const std::atomic_bool &cancel);
QJsonObject restoreProjectArchive(const QString &root, const QString &path, const QByteArray &manifestDigest,
                                  const std::atomic_bool &cancel);
QJsonObject attachProjectTraining(const QString &root, const QJsonObject &project, const QString &launcher,
                                  const QString &adapter, const std::atomic_bool &cancel);

}
