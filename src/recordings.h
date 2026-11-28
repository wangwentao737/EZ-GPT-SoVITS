#pragma once

#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <atomic>

namespace ez {

struct Recording {
    QString source;
    QString name;
    QString originalName;
    QString batch;
    QByteArray digest;
    bool incoming;
};

struct RecordingPlan {
    QList<Recording> files;
    QStringList conflicts;
    QStringList duplicates;
    QStringList replaced;
    int additions = 0;
    QString error;
};

RecordingPlan planRecordings(const QStringList &sources, const QString &current, const QJsonObject &groups,
    const QJsonObject &originalNames, const QString &replace, const QString &batch, const std::atomic_bool &cancel);
QString copyRecordings(const RecordingPlan &plan, const QString &directory, const QString &pendingDirectory,
    const QStringList &pending, const std::atomic_bool &cancel, std::atomic_int &completed);

enum class ClipHealthIssue { None, EmptyText, InvalidAnnotation, MissingAudio, UndecodableAudio, Excluded };

struct TrainingClip {
    QString id;
    QString path;
    QString language;
    QString text;
    bool excluded = false;
};

struct TrainingDataHealth {
    QMap<ClipHealthIssue, QSet<QString>> issues;
    qint64 durationUs = 0;
    int valid = 0;
    int unconfirmedAudio = 0;
    bool cancelled = false;
};

ClipHealthIssue trainingAnnotationIssue(const QString &text, const QString &language);
TrainingDataHealth checkTrainingClips(const QList<TrainingClip> &clips, const std::atomic_bool &cancel,
                                      std::atomic_int &completed);

}
