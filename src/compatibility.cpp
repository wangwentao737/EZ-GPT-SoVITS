#include "compatibility.h"
#include "engine.h"
#include "resources.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <QVersionNumber>
#include <algorithm>
#include <stdexcept>

namespace ez {
namespace {

constexpr auto maxRegistryBytes = 1024 * 1024;
constexpr auto testListFormat = "ez-compatibility-test-v1";
constexpr auto localResultsFormat = "ez-compatibility-local-v1";
constexpr auto inferenceScript = "GPT_SoVITS/inference_webui_fast.py";
constexpr auto legacyAdapter = "0725-cu124";
const QStringList identityScripts{"go-webui.bat", "webui.py", inferenceScript};

[[noreturn]] void invalid(const QString &message)
{
    throw std::runtime_error(message.toStdString());
}

QString operationLanguage(const QString &operation, const QString &language)
{
    return operation == "asr" ? (language.isEmpty() ? QStringLiteral("zh") : language) : QString();
}

bool packageOperation(const QString &operation)
{
    return operation == "start" || operation == "slice" || operation == "asr";
}

QString baseOperation(const QString &operation)
{
    return operation.startsWith("resume_") ? "train_" + operation.mid(7) : operation;
}

bool adapterSupportsOperation(const QString &adapter, const QString &operation)
{
    return adapter != legacyAdapter || operation == "start" || operation == "synthesize";
}

QJsonObject capability(const QJsonObject &entry, const QString &operation, const QString &family, const QString &language)
{
    for (const auto &value : entry.value("capabilities").toArray()) {
        const auto row = value.toObject();
        if (row.value("operation") == operation
            && row.value("family").toString() == (packageOperation(operation) ? QString() : family)
            && row.value("language").toString() == operationLanguage(operation, language))
            return row;
    }
    return {};
}

QJsonObject identity(const EngineInstallation &installation)
{
    return {{"webui.py", installation.mainDigest}, {inferenceScript, installation.inferenceDigest}};
}

QJsonObject identity(const QJsonObject &package)
{
    const auto scripts = package.value("scripts").toObject();
    return {{"webui.py", scripts.value("webui.py")}, {inferenceScript, scripts.value(inferenceScript)}};
}

QJsonObject observedOperationScripts(const QString &directory, const QString &operation, const QString &family,
                                    const QString &language)
{
    QJsonObject result;
    for (const auto &path : resourceScripts(baseOperation(operation), family, operationLanguage(operation, language)))
        result[path] = engineScriptDigest(directory, path);
    return result;
}

QString verificationLanguage(const QString &operation, const QString &language)
{
    return operation == "synthesize" ? language : operationLanguage(operation, language);
}

bool sameCapability(const QJsonObject &left, const QJsonObject &right)
{
    return left.value("operation") == right.value("operation") && left.value("family") == right.value("family")
        && left.value("language") == right.value("language");
}

QJsonObject localCapability(const EngineInstallation &installation, const QString &operation, const QString &family,
                            const QString &language)
{
    const auto scope = verificationLanguage(operation, language);
    for (const auto &value : installation.localResults) {
        const auto row = value.toObject();
        if (row.value("adapter") == installation.adapter && row.value("operation") == operation
            && row.value("family").toString() == (packageOperation(operation) ? QString() : family)
            && (row.value("language").toString() == scope || (operation == "synthesize" && scope.isEmpty())))
            return row;
    }
    return {};
}

QJsonObject officialCapability(const EngineInstallation &installation, const QString &operation, const QString &family,
                               const QString &language)
{
    if (operation == "synthesize" && !installation.entry.isEmpty()
        && installation.entry.value("scripts").toObject().value(inferenceScript) != installation.inferenceDigest)
        return {};
    return capability(installation.entry, operation, family, language);
}

bool hasConclusion(const QJsonObject &row)
{
    return row.value("result") == "passed" || row.value("result") == "failed";
}

bool validLocalRecord(const QJsonObject &row)
{
    static const QRegularExpression digest("^[a-f0-9]{64}$");
    const auto operation = row.value("operation").toString();
    const auto family = row.value("family").toString();
    const auto language = row.value("language").toString();
    const auto adapter = row.value("adapter").toString();
    const auto scripts = row.value("scripts").toObject();
    const auto expected = resourceScripts(baseOperation(operation), family, operationLanguage(operation, language));
    const auto build = row.value("identity").toObject();
    return compatibilityOperations().contains(operation) && supportedEngineAdapters().contains(adapter)
        && adapterSupportsOperation(adapter, operation)
        && (packageOperation(operation) ? family.isEmpty() : adapterFamilies(adapter).contains(family))
        && (!operation.startsWith("resume_") || family == "v5turbo")
        && (operation == "synthesize" ? synthesisLanguages().contains(language)
            : operation == "asr" ? (language == "zh" || language == "yue") : language.isEmpty())
        && digest.match(build.value("webui.py").toString()).hasMatch()
        && digest.match(build.value(inferenceScript).toString()).hasMatch() && build.size() == 2
        && digest.match(row.value("scope").toString()).hasMatch()
        && (operation != "synthesize" || digest.match(row.value("wav_sha256").toString()).hasMatch())
        && scripts.size() == expected.size()
        && std::all_of(expected.cbegin(), expected.cend(), [&](const auto &key) {
               return digest.match(scripts.value(key).toString()).hasMatch();
           });
}

QJsonObject readRegistry(const QByteArray &contents)
{
    if (contents.size() > maxRegistryBytes)
        invalid(QStringLiteral("兼容清单超过 1 MiB。"));
    const auto registry = QJsonDocument::fromJson(contents).object();
    if (registry.value("format") == testListFormat)
        invalid(QStringLiteral("这是本机测试清单。请从适配向导打开工作台测试。"));
    if (registry.value("format").toInt() != 1 || registry.value("revision").toInt() < 1
        || !registry.value("packages").isArray())
        invalid(QStringLiteral("兼容清单格式或修订号无效。"));
    static const QRegularExpression version(R"(^[0-9]+\.[0-9]+\.[0-9]+$)");
    const auto minimum = registry.value("ez_min").toString();
    const auto maximum = registry.value("ez_max").toString();
    const auto app = QVersionNumber::fromString(QStringLiteral(EZ_APP_VERSION));
    if (!version.match(minimum).hasMatch() || !version.match(maximum).hasMatch()
        || app < QVersionNumber::fromString(minimum) || app > QVersionNumber::fromString(maximum))
        invalid(QStringLiteral("此清单的适用范围不包含当前 EZ 版本。"));
    static const QRegularExpression idPattern(R"(^[a-zA-Z0-9][a-zA-Z0-9._-]{0,79}$)");
    static const QRegularExpression sha256("^[a-f0-9]{64}$");
    QSet<QString> ids, signatures;
    for (const auto &value : registry.value("packages").toArray()) {
        const auto entry = value.toObject();
        const auto id = entry.value("id").toString();
        const auto adapter = entry.value("adapter").toString();
        const auto scripts = entry.value("scripts").toObject();
        const auto versionEvidence = entry.value("upstream_version").toObject();
        if (!idPattern.match(id).hasMatch() || ids.contains(id) || entry.value("name").toString().trimmed().isEmpty()
            || entry.value("identity_source").toString().trimmed().isEmpty()
            || !entry.value("capabilities").isArray() || scripts.size() != (scripts.contains("go-webui.bat") ? 3 : 2)
            || adapterContractFile(adapter).isEmpty()
            || (entry.contains("upstream_version") && (versionEvidence.value("value").toString().trimmed().isEmpty()
                || versionEvidence.value("source").toString().trimmed().isEmpty())))
            invalid(QStringLiteral("整合包条目无效、重名或引用了未知适配器：%1").arg(id));
        ids.insert(id);
        QString signature;
        for (const auto &path : identityScripts) {
            if (path == "go-webui.bat" && !scripts.contains(path))
                continue;
            const auto digest = scripts.value(path).toString();
            if (!sha256.match(digest).hasMatch())
                invalid(QStringLiteral("%1 缺少有效的脚本摘要：%2").arg(id, path));
            if (path != "go-webui.bat")
                signature += digest;
        }
        if (signatures.contains(signature))
            invalid(QStringLiteral("多个整合包条目使用相同的匹配依据：%1").arg(id));
        signatures.insert(signature);
        QSet<QString> combinations;
        for (const auto &item : entry.value("capabilities").toArray()) {
            const auto row = item.toObject();
            const auto operation = row.value("operation").toString();
            const auto family = row.value("family").toString();
            const auto language = row.value("language").toString();
            const auto result = row.value("result").toString();
            const auto key = operation + '/' + family + '/' + language;
            if (!compatibilityOperations().contains(operation) || combinations.contains(key)
                || !adapterSupportsOperation(adapter, operation)
                || (packageOperation(operation) ? row.contains("family") : !adapterFamilies(adapter).contains(family))
                || (operation == "asr" ? language != "zh" && language != "yue" : row.contains("language"))
                || (operation.startsWith("resume_") && family != "v5turbo")
                || row.value("resources") != "20261006"
                || (result != "passed" && result != "failed" && result != "unverified")
                || (row.contains("reason") && row.value("reason").toString().trimmed().isEmpty())
                || (result != "unverified" && row.value("report").toString().trimmed().isEmpty()))
                invalid(QStringLiteral("%1 的验证项无效或引用了客户端未实现的操作、家族或资源规则：%2").arg(id, key));
            const auto operationScripts = row.value("scripts").toObject();
            if (row.contains("scripts") && !row.value("scripts").isObject())
                invalid(QStringLiteral("%1 的脚本核对规则无效：%2").arg(id, key));
            for (auto script = operationScripts.constBegin(); script != operationScripts.constEnd(); ++script) {
                if (!resourceRuleIncludesScript(baseOperation(operation), family, language, script.key())
                    || !sha256.match(script.value().toString()).hasMatch())
                    invalid(QStringLiteral("%1 的操作脚本摘要无效：%2").arg(id, script.key()));
            }
            combinations.insert(key);
        }
    }
    return registry;
}

QPair<QString, QString> instanceKey(const QString &directory, const QString &fingerprint)
{
    return {directory.toCaseFolded(), fingerprint};
}

}

QString defaultEngineAdapter() { return "20261006"; }

QJsonObject validatedCompatibilityRegistry(const QByteArray &contents)
{
    return readRegistry(contents);
}

CompatibilityTestList loadCompatibilityTestList(const QString &path)
{
    QFile file(checkedPath(path));
    if (!file.open(QIODevice::ReadOnly))
        invalid(QStringLiteral("无法读取本机测试清单：%1").arg(file.errorString()));
    constexpr auto maxTestListBytes = maxRegistryBytes + 64 * 1024;
    const auto bytes = file.read(maxTestListBytes + 1);
    const auto document = QJsonDocument::fromJson(bytes).object();
    if (bytes.size() > maxTestListBytes || document.value("format") != testListFormat
        || !document.value("registry").isObject() || document.value("engine_directory").toString().isEmpty())
        invalid(QStringLiteral("本机测试清单格式无效。请使用新版适配向导重新导出。"));
    const auto registry = readRegistry(QJsonDocument(document.value("registry").toObject()).toJson(QJsonDocument::Compact));
    const auto packages = registry.value("packages").toArray();
    if (packages.size() != 1)
        invalid(QStringLiteral("本机测试清单应仅包含一个整合包。"));
    const auto directory = engineRoot(QDir(document.value("engine_directory").toString()).filePath("go-webui.bat"));
    const auto package = packages.at(0).toObject();
    const auto scripts = package.value("scripts").toObject();
    for (const auto *script : {"webui.py", inferenceScript}) {
        if (scripts.value(script).toString() != engineScriptDigest(directory, QString::fromLatin1(script)))
            invalid(QStringLiteral("整合包脚本已变更，请重新采集并导出本机测试清单。"));
    }
    return {directory, package, QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()),
        registry.value("revision").toInt()};
}

QStringList supportedEngineAdapters()
{
    return {defaultEngineAdapter(), QString::fromLatin1(legacyAdapter)};
}

QStringList adapterOperations(const QString &adapter)
{
    QStringList supported;
    for (const auto &operation : compatibilityOperations()) {
        if (adapterSupportsOperation(adapter, operation))
            supported.append(operation);
    }
    return supported;
}

QString adapterContractFile(const QString &adapter)
{
    if (adapter == defaultEngineAdapter() || adapter == legacyAdapter)
        return adapter + "-contract.json";
    return {};
}

QStringList adapterFamilies(const QString &adapter)
{
    if (adapter == legacyAdapter)
        return {"v2Pro", "v2ProPlus", "v2"};
    return {"v5turbo", "v5dev", "v2Pro", "v2ProPlus", "v2"};
}

QStringList compatibilityOperations()
{
    return QStringList{"start"} + engineOperations() + QStringList{"resume_sovits", "resume_gpt"};
}

QString compatibilityOperation(const QJsonObject &request)
{
    const auto operation = request.value("operation").toString();
    return (operation == "train_sovits" || operation == "train_gpt") && !request.value("resume_job").toString().isEmpty()
        ? "resume_" + operation.mid(6) : operation;
}

QStringList synthesisLanguages()
{
    return {QStringLiteral("中文"), QStringLiteral("英文"), QStringLiteral("日文"),
        QStringLiteral("粤语"), QStringLiteral("韩文"), QStringLiteral("多语种混合")};
}

QString compatibilityLanguage(const QJsonObject &request)
{
    const auto operation = request.value("operation").toString();
    if (operation == "synthesize")
        return request.value("language").toString(QStringLiteral("中文"));
    return operation == "asr" ? request.value("asr_language").toString("zh") : QString();
}

QString engineScriptDigest(const QString &directory, const QString &relativePath)
{
    QFile file(checkedPath(directory + '/' + relativePath));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? QString::fromLatin1(hash.result().toHex()) : QString();
}

QString EngineInstallation::package() const { return entry.value("id").toString(); }

QString EngineInstallation::operationFingerprint(const QString &operation, const QString &family, const QString &language) const
{
    auto fingerprint = operation == "synthesize" ? mainDigest + '/' + inferenceDigest : mainDigest;
    auto row = officialCapability(*this, operation, family, language);
    if (!hasConclusion(row)) {
        const auto local = localCapability(*this, operation, family, language);
        if (!local.isEmpty())
            row = local;
    }
    const auto scripts = row.value("scripts").toObject();
    if (!scripts.isEmpty()) {
        QCryptographicHash digest(QCryptographicHash::Sha256);
        for (const auto &path : scripts.keys())
            digest.addData((path + '=' + scripts.value(path).toString() + '\n').toUtf8());
        fingerprint += '/' + QString::fromLatin1(digest.result().toHex());
    }
    return fingerprint;
}

QString EngineInstallation::description() const
{
    if (!error.isEmpty())
        return error;
    if (entry.isEmpty()) {
        auto detail = localResults.isEmpty() ? QStringLiteral("版本未确认 · 此整合包的脚本摘要尚未登记")
            : QStringLiteral("本机已验证 · 按操作、家族和语种使用");
        if (!identityNote.isEmpty())
            detail += '\n' + identityNote;
        return detail;
    }
    QStringList details{QStringLiteral("%1 · %2").arg(entry.value("name").toString(), entry.value("identity_source").toString())};
    const auto version = entry.value("upstream_version").toObject();
    if (!version.isEmpty())
        details << QStringLiteral("上游声明 %1 · %2").arg(version.value("value").toString(), version.value("source").toString());
    if (!identityNote.isEmpty())
        details << identityNote;
    return details.join('\n');
}

QString EngineInstallation::issue(const QString &operation, const QString &family, const QString &language, bool trial) const
{
    return check(operation, family, language, trial).message;
}

CompatibilityCheck EngineInstallation::check(const QString &operation, const QString &family, const QString &language, bool trial) const
{
    using Action = CompatibilityAction;
    if (!error.isEmpty())
        return {error, directory.isEmpty() ? Action::SwitchPackage : Action::Details};
    const auto published = officialCapability(*this, operation, family, language);
    if (operation == "synthesize" && language.isEmpty() && !hasConclusion(published)
        && !localCapability(*this, operation, family, {}).isEmpty()) {
        CompatibilityCheck firstIssue;
        for (const auto &item : synthesisLanguages()) {
            if (localCapability(*this, operation, family, item).isEmpty())
                continue;
            const auto problem = check(operation, family, item, trial);
            if (problem.message.isEmpty())
                return {};
            if (firstIssue.message.isEmpty())
                firstIssue = problem;
        }
        if (!firstIssue.message.isEmpty())
            return firstIssue;
    }
    try {
        const auto start = resourceIssue(directory, "start", {});
        if (!start.isEmpty())
            return {start, Action::Recheck};
        if (!adapterSupportsOperation(adapter, operation))
            return {QStringLiteral("%1 适配器尚未开放%2。").arg(adapter, operationLabel(operation)), Action::SwitchPackage};
        if (operation == "synthesize" && !adapterFamilies(adapter).contains(family))
            return {QStringLiteral("%1 适配器尚未支持此模型家族：%2").arg(adapter, family), Action::SwitchPackage};
        const auto shared = interfaces.value(baseOperation(operation));
        const auto runtime = operation == "synthesize" ? interfaces.value("synthesize_fast/" + family, shared) : shared;
        if (!runtime.isEmpty())
            return {runtime, Action::Details};
        const auto localResult = hasConclusion(published) ? QJsonObject() : localCapability(*this, operation, family, language);
        if (operation == "synthesize" && !entry.isEmpty() && localResult.isEmpty()) {
            const auto expected = entry.value("scripts").toObject().value(inferenceScript).toString();
            if (!inferenceDigest.isEmpty() && inferenceDigest != expected)
                return {QStringLiteral("合成接口已变化，脚本摘要与登记不符：%1").arg(inferenceScript), Action::Adapt};
        }
        const auto row = localResult.isEmpty() ? published : localResult;
        if (row.value("result") == "failed")
            return {QStringLiteral("%1\n%2").arg(row.value("reason").toString(QStringLiteral("EZ 验证未通过。")),
                                                row.value("report").toString()), Action::Details};
        const auto local = resourceIssue(directory, baseOperation(operation), family, operationLanguage(operation, language));
        if (!local.isEmpty())
            return {local, Action::Recheck};
        const auto scripts = row.value("scripts").toObject();
        for (auto script = scripts.constBegin(); script != scripts.constEnd(); ++script) {
            if (engineScriptDigest(directory, script.key()) != script.value().toString()) {
                return {localResult.isEmpty() ? QStringLiteral("%1的脚本摘要与登记不符：%2").arg(operationLabel(operation), script.key())
                    : QStringLiteral("%1的脚本在本机验收后发生变化，请重新验收：%2").arg(operationLabel(operation), script.key()),
                    testScope.isEmpty() ? Action::Adapt : Action::Recheck};
            }
        }
        if (operation.startsWith("resume_")) {
            const auto resume = resumeEngineIssue(directory, family, baseOperation(operation), adapter);
            if (!resume.isEmpty())
                return {resume, Action::Details};
        }
        if (row.value("result") == "passed" || !localResult.isEmpty())
            return {};
        if (trial && operation == "synthesize" && entry.isEmpty() && connected)
            return {};
        if (operation == "synthesize" && !language.isEmpty() && !localCapability(*this, operation, family, {}).isEmpty())
            return {QStringLiteral("%1 · %2合成尚未通过本机验收。").arg(family, language), Action::Adapt};
        const auto label = packageOperation(operation) ? operationLabel(operation) : family + " · " + operationLabel(operation);
        return {QStringLiteral("%1尚未验证。%2").arg(label,
            entry.isEmpty() && localResults.isEmpty() ? description() : QString()),
            testScope.isEmpty() ? Action::Adapt : Action::Details};
    } catch (const std::exception &error) {
        return {QString::fromUtf8(error.what()), Action::Recheck};
    }
}

QStringList EngineInstallation::families(const QStringList &operations) const
{
    QStringList available;
    for (const auto &family : adapterFamilies(adapter)) {
        if (std::all_of(operations.cbegin(), operations.cend(), [&](const auto &operation) {
                return issue(operation, family).isEmpty();
            }))
            available.append(family);
    }
    return available;
}

QString EngineInstallation::report(const QString &operation, const QString &family) const
{
    if (locallyVerified(operation, family)) {
        if (operation != "synthesize")
            return QStringLiteral("本机验收");
        QStringList verified;
        for (const auto &language : synthesisLanguages()) {
            if (locallyVerified(operation, family, language))
                verified.append(language);
        }
        return verified.join(QStringLiteral("、"));
    }
    return officialCapability(*this, operation, family, {}).value("report").toString();
}

bool EngineInstallation::locallyVerified(const QString &operation, const QString &family, const QString &language) const
{
    return !hasConclusion(officialCapability(*this, operation, family, language))
        && !localCapability(*this, operation, family, language).isEmpty() && issue(operation, family, language).isEmpty();
}

bool EngineInstallation::includesTest(const QString &operation, const QString &family, const QString &language) const
{
    return !testScope.isEmpty() && capability(entry, operation, family, language).value("result") == "passed";
}

QJsonObject EngineInstallation::testReceipt(const QString &operation, const QString &family, const QString &language) const
{
    if (!connected || !includesTest(operation, family, language)
        || !issue(operation, family, language).isEmpty()
        || (operation == "synthesize" && !synthesisLanguages().contains(language)))
        return {};
    const auto selectedFamily = packageOperation(operation) ? QString() : family;
    return {{"scope", testScope}, {"adapter", adapter}, {"identity", identity(*this)},
        {"operation", operation}, {"family", selectedFamily}, {"language", verificationLanguage(operation, language)},
        {"scripts", observedOperationScripts(directory, operation, selectedFamily, language)}};
}

CompatibilityRegistry::CompatibilityRegistry(const QString &data, EngineManager &engine)
    : QObject(nullptr), cache_(data + "/compat-registry-v1.json"),
      localCache_(data + "/compat-local-v1.json"), engine_(engine)
{
    QFile bundled(":/compat/registry-v1.json");
    if (!bundled.open(QIODevice::ReadOnly))
        invalid(QStringLiteral("缺少内置兼容清单。"));
    registry_ = readRegistry(bundled.read(maxRegistryBytes + 1));
    try {
        QFile cache(checkedPath(cache_));
        if (cache.open(QIODevice::ReadOnly)) {
            const auto saved = readRegistry(cache.read(maxRegistryBytes + 1));
            if (saved.value("revision").toInt() > revision()) {
                registry_ = saved;
                usingCache_ = true;
            }
        }
    } catch (const std::exception &) {
        // A cache from an older client or an interrupted import leaves the bundled registry available.
    }
    try {
        QFile file(checkedPath(localCache_));
        if (file.open(QIODevice::ReadOnly)) {
            const auto bytes = file.read(maxRegistryBytes + 1);
            const auto state = QJsonDocument::fromJson(bytes).object();
            if (bytes.size() <= maxRegistryBytes && state.value("format") == localResultsFormat) {
                for (const auto &value : state.value("records").toArray()) {
                    if (validLocalRecord(value.toObject()))
                        localRecords_.append(value);
                }
            }
        }
    } catch (const std::exception &) {
        // An unavailable local store leaves the published registry usable.
    }
    connect(&engine_, &EngineManager::readinessChanged, this, [this](bool ready) {
        if (ready) {
            auto &known = interfaceChecks_[instanceKey(engine_.root(), engine_.fingerprint())];
            auto observed = engine_.interfaceIssues();
            for (auto issue = known.cbegin(); issue != known.cend(); ++issue) {
                if (issue.key().startsWith("synthesize_fast/"))
                    observed.insert(issue.key(), issue.value());
            }
            known = std::move(observed);
        }
        emit changed();
    });
}

EngineInstallation CompatibilityRegistry::inspect(const QString &launcher) const
{
    EngineInstallation result;
    result.adapter = defaultEngineAdapter();
    if (launcher.isEmpty()) {
        result.error = QStringLiteral("请在「设置」中选择整合包。");
        return result;
    }
    try {
        result.directory = engineRoot(launcher);
        QJsonObject observed;
        for (const auto &path : identityScripts)
            observed[path] = engineScriptDigest(result.directory, path);
        result.mainDigest = observed.value("webui.py").toString();
        result.inferenceDigest = observed.value(inferenceScript).toString();
        result.fingerprint = engineFingerprint(result.directory);
        auto packages = registry_.value("packages").toArray();
        if (testing() && test_.directory.compare(result.directory, Qt::CaseInsensitive) == 0) {
            const auto scripts = test_.package.value("scripts").toObject();
            if (scripts.value("webui.py") != observed.value("webui.py")
                || scripts.value(inferenceScript) != observed.value(inferenceScript)) {
                result.error = QStringLiteral("整合包已变更。请重新采集并导出本机测试清单。");
                return result;
            }
            packages = QJsonArray{test_.package};
            result.testScope = test_.scope;
        }
        QList<QJsonObject> candidates;
        for (const auto &value : packages) {
            const auto entry = value.toObject();
            const auto scripts = entry.value("scripts").toObject();
            if (scripts.value("webui.py") != observed.value("webui.py"))
                continue;
            if (scripts.value(inferenceScript) == observed.value(inferenceScript)) {
                candidates = {entry};
                break;
            }
            candidates.append(entry);
        }
        if (candidates.size() > 1)
            result.error = QStringLiteral("多个登记构建的主入口相同，推理脚本摘要无法消除匹配冲突。");
        if (candidates.size() == 1) {
            result.entry = candidates.constFirst();
            result.adapter = result.entry.value("adapter").toString();
            const auto referenceLauncher = result.entry.value("scripts").toObject().value("go-webui.bat").toString();
            if (!referenceLauncher.isEmpty() && referenceLauncher != observed.value("go-webui.bat").toString())
                result.identityNote = QStringLiteral("启动 BAT 与采集样本有差异，启动后按实际接口检查。");
        }
        if (!testing()) {
            const auto build = identity(result);
            bool stale = false;
            for (const auto &value : localRecords_) {
                const auto record = value.toObject();
                const auto adapter = record.value("adapter").toString();
                if (record.value("identity") != build) {
                    stale |= record.value("directory").toString().compare(result.directory, Qt::CaseInsensitive) == 0;
                    continue;
                }
                if (result.entry.isEmpty())
                    result.adapter = adapter;
                result.localResults.append(record);
            }
            if (stale && result.localResults.isEmpty()) {
                if (!result.identityNote.isEmpty())
                    result.identityNote += '\n';
                result.identityNote += QStringLiteral("身份脚本已变化，先前的本机验收结果需要复核。");
            }
        }
        result.interfaces = interfaceChecks_.value(instanceKey(result.directory, result.fingerprint));
        result.connected = engine_.ready() && engine_.root().compare(result.directory, Qt::CaseInsensitive) == 0
            && engine_.fingerprint() == result.fingerprint && engine_.adapter() == result.adapter;
    } catch (const std::exception &error) {
        result.error = QString::fromUtf8(error.what());
    }
    return result;
}

int CompatibilityRegistry::revision() const { return registry_.value("revision").toInt(); }

void CompatibilityRegistry::beginTest(CompatibilityTestList test)
{
    test_ = std::move(test);
    emit changed();
}

void CompatibilityRegistry::endTest()
{
    test_ = {};
    emit changed();
}

void CompatibilityRegistry::saveLocalResults(const QJsonArray &records)
{
    const auto bytes = QJsonDocument(QJsonObject{{"format", localResultsFormat}, {"records", records}})
        .toJson(QJsonDocument::Compact);
    if (bytes.size() > maxRegistryBytes)
        invalid(QStringLiteral("本机验收记录超过 1 MiB。"));
    QSaveFile file(checkedPath(localCache_));
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        invalid(QStringLiteral("无法保存本机验收结果：%1").arg(file.errorString()));
    localRecords_ = records;
    emit changed();
}

int CompatibilityRegistry::applyLocalResults(const QString &launcher, const CompatibilityTestList &test,
                                             const QJsonArray &proofs)
{
    if (testing())
        invalid(QStringLiteral("请回到常用工作台应用本机验收结果。"));
    const auto target = inspect(launcher);
    const auto build = identity(test.package);
    const auto adapter = test.package.value("adapter").toString();
    if (!target.error.isEmpty() || identity(target) != build)
        invalid(QStringLiteral("当前整合包与验收目标的身份脚本不一致，请切回脚本一致的整合包再应用。"));
    if (!target.entry.isEmpty() && target.adapter != adapter)
        invalid(QStringLiteral("验收适配器与当前整合包的登记适配器不一致。"));
    const auto startupIssue = resourceIssue(target.directory, "start", {});
    if (!startupIssue.isEmpty())
        invalid(startupIssue);
    QJsonArray accepted;
    for (const auto &value : proofs) {
        auto row = value.toObject();
        const auto operation = row.value("operation").toString();
        const auto family = row.value("family").toString();
        const auto language = row.value("language").toString();
        if (!validLocalRecord(row) || row.value("scope") != test.scope || row.value("identity") != build
            || row.value("adapter") != adapter || capability(test.package, operation, family, language).value("result") != "passed")
            invalid(QStringLiteral("本机实测记录与测试清单不一致，请重新验收。"));
        if (hasConclusion(officialCapability(target, operation, family, language)))
            continue;
        const auto problem = resourceIssue(target.directory, baseOperation(operation), family, operationLanguage(operation, language));
        if (!problem.isEmpty() || row.value("scripts") != observedOperationScripts(target.directory, operation, family, language))
            invalid(QStringLiteral("「%1」的脚本或资源与验收时的条件不一致。%2").arg(operationLabel(operation), problem));
        const auto base = baseOperation(operation);
        const auto sharedIssue = target.interfaces.value(base);
        const auto interfaceIssue = operation == "synthesize"
            ? target.interfaces.value("synthesize_fast/" + family, sharedIssue) : sharedIssue;
        if (!interfaceIssue.isEmpty())
            invalid(interfaceIssue);
        row["directory"] = target.directory;
        row["baseline_revision"] = test.revision;
        accepted.append(row);
    }
    if (accepted.isEmpty())
        return 0;
    auto records = accepted;
    for (const auto &value : localRecords_) {
        const auto row = value.toObject();
        if (row.value("identity") != build || (row.value("adapter") == adapter
            && std::none_of(accepted.begin(), accepted.end(), [&](const auto &item) {
                   return sameCapability(row, item.toObject());
               })))
            records.append(value);
    }
    saveLocalResults(records);
    return accepted.size();
}

void CompatibilityRegistry::revokeLocalResults(const QString &launcher)
{
    const auto installation = inspect(launcher);
    if (installation.localResults.isEmpty())
        return;
    QJsonArray remaining;
    for (const auto &value : localRecords_) {
        if (value.toObject().value("identity") != identity(installation))
            remaining.append(value);
    }
    saveLocalResults(remaining);
}

QString CompatibilityRegistry::install(const QByteArray &contents)
{
    const auto candidate = readRegistry(contents);
    const auto next = candidate.value("revision").toInt();
    if (next < revision())
        invalid(QStringLiteral("此清单修订 %1 早于当前修订 %2。").arg(next).arg(revision()));
    if (next == revision()) {
        if (candidate != registry_)
            invalid(QStringLiteral("同一修订号包含不同的清单内容。"));
        return QStringLiteral("兼容清单已是最新 · 修订 %1").arg(revision());
    }
    QSaveFile file(checkedPath(cache_));
    if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size() || !file.commit())
        invalid(QStringLiteral("无法保存兼容清单：%1").arg(file.errorString()));
    registry_ = candidate;
    usingCache_ = true;
    emit changed();
    return QStringLiteral("已更新兼容清单 · 修订 %1").arg(revision());
}

void CompatibilityRegistry::checkOnline()
{
    if (downloading_)
        return;
    if (!network_)
        network_ = new QNetworkAccessManager(this);
    QNetworkRequest request(QUrl("https://api.github.com/repos/wangwentao737/EZ-GPT-SoVITS/contents/compat/registry-v1.json?ref=main"));
    request.setRawHeader("Accept", "application/vnd.github.raw+json");
    request.setRawHeader("User-Agent", "EZ-GPT-SoVITS");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setTransferTimeout(10000);
    auto *reply = network_->get(request);
    downloading_ = true;
    QTimer::singleShot(12000, reply, [reply] { if (reply->isRunning()) reply->abort(); });
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > maxRegistryBytes)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        downloading_ = false;
        reply->deleteLater();
        try {
            if (reply->error() != QNetworkReply::NoError
                || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
                invalid(QStringLiteral("无法从 GitHub 读取兼容清单：%1").arg(reply->errorString()));
            const auto message = install(reply->read(maxRegistryBytes + 1));
            emit onlineCheckSucceeded();
            emit updateFinished(message);
        } catch (const std::exception &error) {
            emit updateFinished(QStringLiteral("未能检查最新清单。%1 继续使用修订 %2。")
                .arg(QString::fromUtf8(error.what())).arg(revision()));
        }
    });
}

void CompatibilityRegistry::recordInferenceIssue(const QString &launcher, const QString &fingerprint,
                                                 const QString &family, const QString &issue)
{
    interfaceChecks_[instanceKey(engineRoot(launcher), fingerprint)]["synthesize_fast/" + family] = issue;
    emit changed();
}

void CompatibilityRegistry::clearInterfaceIssues(const QString &launcher)
{
    const auto installation = inspect(launcher);
    if (!installation.directory.isEmpty())
        interfaceChecks_.remove(instanceKey(installation.directory, installation.fingerprint));
    emit changed();
}

}
