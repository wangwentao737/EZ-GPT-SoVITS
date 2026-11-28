#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QStringList>

class QNetworkAccessManager;

namespace ez {

class EngineManager;

enum class CompatibilityAction { None, Details, Recheck, SwitchPackage, Adapt };

struct CompatibilityCheck {
    QString message;
    CompatibilityAction action = CompatibilityAction::None;
};

struct EngineInstallation {
    QString directory;
    QString fingerprint;
    QString mainDigest;
    QString inferenceDigest;
    QString adapter;
    QString error;
    QString identityNote;
    QJsonObject entry;
    QJsonArray localResults;
    QString testScope;
    QMap<QString, QString> interfaces;
    bool connected = false;

    QString package() const;
    QString description() const;
    QString operationFingerprint(const QString &operation, const QString &family, const QString &language) const;
    QString issue(const QString &operation, const QString &family = {}, const QString &language = {},
                  bool trial = false) const;
    CompatibilityCheck check(const QString &operation, const QString &family = {}, const QString &language = {},
                             bool trial = false) const;
    QStringList families(const QStringList &operations) const;
    QString report(const QString &operation, const QString &family) const;
    bool locallyVerified(const QString &operation, const QString &family = {}, const QString &language = {}) const;
    bool includesTest(const QString &operation, const QString &family = {}, const QString &language = {}) const;
    QJsonObject testReceipt(const QString &operation, const QString &family = {}, const QString &language = {}) const;
};

QStringList adapterFamilies(const QString &adapter = {});
QStringList compatibilityOperations();
QString compatibilityOperation(const QJsonObject &request);
QString compatibilityLanguage(const QJsonObject &request);
QStringList synthesisLanguages();
QString adapterContractFile(const QString &adapter);
QString defaultEngineAdapter();
QString engineScriptDigest(const QString &directory, const QString &relativePath);
QJsonObject validatedCompatibilityRegistry(const QByteArray &contents);
QStringList supportedEngineAdapters();
QStringList adapterOperations(const QString &adapter);

struct CompatibilityTestList {
    QString directory;
    QJsonObject package;
    QString scope;
    int revision = 0;
};

CompatibilityTestList loadCompatibilityTestList(const QString &path);

class CompatibilityRegistry final : public QObject {
    Q_OBJECT
public:
    CompatibilityRegistry(const QString &data, EngineManager &engine);

    EngineInstallation inspect(const QString &launcher) const;
    int revision() const;
    QString cachedRegistryPath() const { return usingCache_ ? cache_ : QString(); }
    bool testing() const { return !test_.package.isEmpty(); }
    void beginTest(CompatibilityTestList test);
    void endTest();
    int applyLocalResults(const QString &launcher, const CompatibilityTestList &test, const QJsonArray &proofs);
    void revokeLocalResults(const QString &launcher);
    QString install(const QByteArray &contents);
    void checkOnline();
    void recordInferenceIssue(const QString &launcher, const QString &fingerprint, const QString &family,
                              const QString &issue);
    void clearInterfaceIssues(const QString &launcher);

signals:
    void changed();
    void updateFinished(const QString &message);
    void onlineCheckSucceeded();

private:
    QString cache_;
    QString localCache_;
    QJsonObject registry_;
    QJsonArray localRecords_;
    CompatibilityTestList test_;
    EngineManager &engine_;
    QMap<QPair<QString, QString>, QMap<QString, QString>> interfaceChecks_;
    QNetworkAccessManager *network_ = nullptr;
    bool downloading_ = false;
    bool usingCache_ = false;

    void saveLocalResults(const QJsonArray &records);
};

}
