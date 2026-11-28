#include "compatverification.h"
#include "engine.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QtEndian>
#include <stdexcept>

namespace ez {
namespace {

void execute(QSqlQuery &query)
{
    if (!query.exec())
        throw std::runtime_error(query.lastError().text().toStdString());
}

bool tableExists(const QSqlDatabase &database, const QString &name)
{
    QSqlQuery query(database);
    query.prepare("SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
    query.addBindValue(name);
    execute(query);
    return query.next();
}

QJsonObject testCase(const QJsonObject &request)
{
    const auto operation = compatibilityOperation(request);
    const auto family = operation == "slice" || operation == "asr" ? QString() : request.value("family").toString();
    return {{"operation", operation}, {"family", family}, {"language", compatibilityLanguage(request)}};
}

QString caseKey(const QJsonObject &row)
{
    return row.value("operation").toString() + '/' + row.value("family").toString() + '/' + row.value("language").toString();
}

bool sameProofContext(const QJsonObject &proof, const CompatibilityTestList &test)
{
    const auto scripts = test.package.value("scripts").toObject();
    const auto identity = proof.value("identity").toObject();
    return proof.value("scope") == test.scope && proof.value("adapter") == test.package.value("adapter")
        && identity.value("webui.py") == scripts.value("webui.py")
        && identity.value("GPT_SoVITS/inference_webui_fast.py") == scripts.value("GPT_SoVITS/inference_webui_fast.py");
}

bool validTestWave(const QString &workspace, const QString &job, const QJsonObject &result, const QJsonObject &proof)
{
    const auto artifact = proof.value("wave").toString();
    const auto sha256 = result.value("sha256").toString();
    if (artifact.isEmpty() || QDir::isAbsolutePath(artifact) || QDir::cleanPath(artifact) != artifact
        || result.value("archive_job") != job || sha256.size() != 64 || !result.contains("bytes"))
        return false;
    try {
        const auto path = checkedPath(QDir(workspace).filePath(artifact));
        return path.startsWith(workspace + '/', Qt::CaseInsensitive) && validArchivedWave(path, result);
    } catch (const std::exception &) {
        return false;
    }
}

}

bool validArchivedWave(const QString &path, const QJsonObject &receipt)
{
    QFile file(checkedPath(path));
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 44)
        return false;
    const auto header = file.read(12);
    if (header.size() != 12 || !header.startsWith("RIFF") || header.mid(8) != "WAVE"
        || qFromLittleEndian<quint32>(header.constData() + 4) + qint64(8) != file.size())
        return false;
    if (!receipt.contains("sha256") && !receipt.contains("bytes"))
        return true; // Receipts written before audio checksums were recorded.
    const auto digest = receipt.value("sha256").toString().toLatin1();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return receipt.value("bytes").toInteger() == file.size() && digest.size() == 64
        && file.seek(0) && hash.addData(&file) && hash.result().toHex() == digest;
}

CompatibilityTestEvidence readCompatibilityTestEvidence(const QString &manifestPath)
{
    const auto manifest = checkedPath(manifestPath);
    CompatibilityTestEvidence evidence{loadCompatibilityTestList(manifest), {}, {}};
    const auto workspace = checkedPath(QFileInfo(manifest).absolutePath() + "/test-workspace");
    const auto path = checkedPath(workspace + "/library.sqlite");
    if (!QFileInfo(path).isFile())
        return evidence;
    const auto launcher = evidence.test.directory + "/go-webui.bat";
    const auto name = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto release = qScopeGuard([&] { QSqlDatabase::removeDatabase(name); });
    auto database = QSqlDatabase::addDatabase("QSQLITE", name);
    database.setDatabaseName(path);
    database.setConnectOptions("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=2000");
    if (!database.open())
        throw std::runtime_error(database.lastError().text().toStdString());

    if (tableExists(database, "adaptation_start_checks")) {
        QSqlQuery query(database);
        query.prepare("SELECT checked,proof FROM adaptation_start_checks WHERE scope=? AND launcher=? COLLATE NOCASE");
        query.addBindValue(evidence.test.scope);
        query.addBindValue(launcher);
        execute(query);
        if (query.next()) {
            auto proof = QJsonDocument::fromJson(query.value(1).toByteArray()).object();
            if (sameProofContext(proof, evidence.test) && proof.value("operation") == "start") {
                proof["verified_at"] = query.value(0).toString();
                evidence.passed.append(proof);
            } else {
                evidence.failed.append(QJsonObject{{"operation", "start"}, {"family", ""}, {"language", ""}});
            }
        }
    }

    if (tableExists(database, "jobs")) {
        EngineInstallation planned;
        planned.entry = evidence.test.package;
        planned.testScope = evidence.test.scope;
        QSqlQuery query(database);
        query.prepare("SELECT id,created,operation,state,request,result FROM jobs WHERE launcher=? COLLATE NOCASE "
                      "AND state IN ('succeeded','failed') AND json_valid(CAST(request AS TEXT)) "
                      "AND json_extract(CAST(request AS TEXT),'$.adaptation_test_scope')=? ORDER BY rowid DESC");
        query.addBindValue(launcher);
        query.addBindValue(evidence.test.scope);
        execute(query);
        QSet<QString> passed, failed;
        QJsonArray failures;
        while (query.next()) {
            const auto id = query.value(0).toString();
            const auto request = QJsonDocument::fromJson(query.value(4).toByteArray()).object();
            if (QUuid(id).isNull() || request.value("operation") != query.value(2).toString()
                || request.value("compatibility_trial").toBool())
                continue;
            const auto selection = testCase(request);
            const auto key = caseKey(selection);
            if (passed.contains(key) || !planned.includesTest(selection.value("operation").toString(),
                selection.value("family").toString(), selection.value("language").toString()))
                continue;
            const auto result = QJsonDocument::fromJson(query.value(5).toByteArray()).object();
            auto proof = result.value("adaptation_test").toObject();
            const bool synthesis = selection.value("operation") == "synthesize";
            if (query.value(3).toString() == "succeeded" && sameProofContext(proof, evidence.test)
                && caseKey(proof) == key && (!synthesis || validTestWave(workspace, id, result, proof))) {
                proof.remove("wave");
                proof["job"] = id;
                if (!proof.contains("verified_at"))
                    proof["verified_at"] = query.value(1).toString();
                if (synthesis)
                    proof["wav_sha256"] = result.value("sha256");
                evidence.passed.append(proof);
                passed.insert(key);
            } else if (!failed.contains(key)) {
                auto failure = selection;
                failure["job"] = id;
                failures.append(failure);
                failed.insert(key);
            }
        }
        for (const auto &failure : failures) {
            if (!passed.contains(caseKey(failure.toObject())))
                evidence.failed.append(failure);
        }
    }
    return evidence;
}

}
