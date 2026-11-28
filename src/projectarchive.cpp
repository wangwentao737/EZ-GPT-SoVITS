#include "projectarchive.h"

#include "engine.h"
#include "jobs.h"
#include "resources.h"
#include "workspacepaths.h"

#include <windows.h>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace ez {
namespace {

const QByteArray magic("EZPROJ1\n", 8);
constexpr qint64 headerSize = 16;
constexpr qint64 manifestLimit = 64 * 1024 * 1024;
const QStringList projectFields{"name", "speaker", "language", "family", "reviews", "clip_ids",
    "raw_batches", "raw_original_names", "last_raw_batch", "clips_batches", "clips_original_names",
    "last_clips_batch", "sliced_from_batches", "pending_recordings", "replace_sliced_batches",
    "annotation_automatic", "training_settings"};
const QStringList voiceFields{"name", "family", "prompt", "prompt_language", "default_language",
    "gpt_name", "sovits_name", "reference_name", "split", "speed", "top_k", "top_p", "temperature", "seed"};
const QStringList folderFields{"raw", "raw_pending", "clips"};
const QStringList fileFields{"annotation", "gpt", "sovits", "reference"};

void require(bool condition, const QString &message)
{
    if (!condition)
        throw std::runtime_error(message.toStdString());
}

void checkCancel(const std::atomic_bool &cancel)
{
    require(!cancel.load(), QStringLiteral("已取消项目归档操作。"));
}

QByteArray json(const QJsonObject &record)
{
    return QJsonDocument(record).toJson(QJsonDocument::Compact);
}

QJsonObject fields(const QJsonObject &record, const QStringList &keys)
{
    QJsonObject result;
    for (const auto &key : keys) {
        if (record.contains(key))
            result.insert(key, record.value(key));
    }
    return result;
}

QString keyPath(const QString &path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path)).toCaseFolded();
}

bool within(const QString &path, const QString &parent)
{
    return keyPath(path).startsWith(keyPath(parent) + '/');
}

QString safeRelative(const QString &path)
{
    static const QRegularExpression invalid(R"([\x00-\x1f<>:"\\|?*~])");
    static const QRegularExpression device(R"(^(con|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³]|conin\$|conout\$)(\.|$))",
                                           QRegularExpression::CaseInsensitiveOption);
    require(!path.isEmpty() && path.size() <= 32000 && !QDir::isAbsolutePath(path) && !invalid.match(path).hasMatch()
        && QDir::cleanPath(path) == path, QStringLiteral("项目备份中的相对路径无效。"));
    for (const auto &part : path.split('/')) {
        require(!part.isEmpty() && part != "." && part != ".." && !part.endsWith(' ') && !part.endsWith('.')
            && !device.match(part).hasMatch(), QStringLiteral("项目备份中的文件名无法安全恢复。"));
    }
    return path;
}

QString beneath(const QString &parent, const QString &relative)
{
    return checkedPath(parent + '/' + safeRelative(relative));
}

void execute(QSqlQuery &query)
{
    if (!query.exec())
        throw std::runtime_error(query.lastError().text().toStdString());
}

QSqlDatabase connectArchiveDatabase(const QString &connection, const QString &root, bool readOnly)
{
    auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
    db.setDatabaseName(checkedPath(root + "/library.sqlite"));
    db.setConnectOptions(readOnly ? "QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000" : "QSQLITE_BUSY_TIMEOUT=5000");
    if (!db.open())
        throw std::runtime_error(db.lastError().text().toStdString());
    return db;
}

QString transfer(QIODevice &input, QIODevice *output, qint64 bytes, const std::atomic_bool &cancel)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (bytes > 0) {
        checkCancel(cancel);
        const auto data = input.read(qMin<qint64>(bytes, 1024 * 1024));
        require(!data.isEmpty(), QStringLiteral("文件读取中断或长度不符。"));
        require(!output || output->write(data) == data.size(), QStringLiteral("写入失败，请检查目标目录和磁盘空间。"));
        hash.addData(data);
        bytes -= data.size();
    }
    checkCancel(cancel);
    return QString::fromLatin1(hash.result().toHex());
}

void addFile(ProjectArchivePlan &plan, const QString &relative, const QString &source, const std::atomic_bool &cancel)
{
    checkCancel(cancel);
    const auto path = safeRelative(relative);
    QFile file(checkedPath(source));
    plan.inputPaths.insert(keyPath(source));
    if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly)) {
        auto missing = plan.manifest.value("missing").toArray();
        missing.append(path);
        plan.manifest["missing"] = missing;
        return;
    }
    const auto bytes = file.size();
    const auto sha = transfer(file, nullptr, bytes, cancel);
    require(file.size() == bytes, QStringLiteral("文件在预览期间发生变化，请重新备份。"));
    auto entries = plan.manifest.take("files").toArray();
    entries.append(QJsonObject{{"path", path}, {"sha256", sha}, {"size", bytes}});
    plan.manifest["files"] = std::move(entries);
    if (!plan.sources.contains(sha))
        plan.sources.insert(sha, file.fileName());
}

QSet<QString> addFolder(ProjectArchivePlan &plan, const QString &relative, const QString &source,
                        const std::atomic_bool &cancel)
{
    const auto root = checkedPath(source);
    QSet<QString> names;
    if (!QFileInfo(root).isDir()) {
        auto missing = plan.manifest.value("missing").toArray();
        missing.append(relative);
        plan.manifest["missing"] = missing;
        return names;
    }
    QDirIterator files(root, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        const auto path = files.next();
        const auto name = QDir(root).relativeFilePath(path);
        names.insert(name);
        addFile(plan, relative + '/' + name, path, cancel);
    }
    return names;
}

void addTrainingFiles(ProjectArchivePlan &plan, QSqlQuery &query, const QString &root, const QJsonObject &project,
                      const std::atomic_bool &cancel)
{
    const auto dataset = project.value("dataset").toString();
    const auto saved = project.value("archived_training").toObject();
    if (dataset.isEmpty() && !saved.isEmpty()) {
        const auto directory = project.value("directory").toString();
        addFolder(plan, "training", directory + "/training", cancel);
        if (saved.contains("receipt"))
            addFolder(plan, "checkpoints", directory + "/checkpoints", cancel);
        plan.manifest["training"] = saved;
        return;
    }
    if (dataset.isEmpty())
        return;
    const auto launcher = project.value("engine").toString();
    QString logs;
    try {
        logs = engineRoot(launcher) + "/logs";
    } catch (const std::exception &) {
        auto missing = plan.manifest.value("missing").toArray();
        missing.append("training");
        plan.manifest["missing"] = missing;
        return;
    }
    const auto experiment = project.value("experiment").toString();
    static const QRegularExpression runName("^ez_[0-9a-f]{32}$");
    if (!runName.match(experiment).hasMatch() || keyPath(logs + '/' + experiment) != keyPath(dataset))
        return;
    QJsonObject training{{"dataset", "training"}, {"sample_count", project.value("sampleCount")}};
    for (const QString &name : {QStringLiteral("ez-dataset.json"), QStringLiteral("2-name2text.txt"),
                                 QStringLiteral("6-name2semantic.tsv")})
        addFile(plan, "training/" + name, dataset + '/' + name, cancel);
    const auto family = project.value("family").toString();
    for (const QString &name : {QStringLiteral("3-bert"), QStringLiteral("4-cnhubert"), QStringLiteral("5-wav32k"),
                                QStringLiteral("7-sv_cn")}) {
        if (QFileInfo(dataset + '/' + name).isDir() || name == "4-cnhubert" || name == "5-wav32k")
            addFolder(plan, "training/" + name, dataset + '/' + name, cancel);
    }
    plan.manifest["training"] = training;
    if (family != "v5turbo" || project.contains("gpt"))
        return;
    const auto operation = project.value("sovits").toString().isEmpty() ? QStringLiteral("train_sovits") : QStringLiteral("train_gpt");
    query.prepare("SELECT id,state,request FROM jobs WHERE launcher=? COLLATE NOCASE AND operation=? ORDER BY rowid DESC");
    query.addBindValue(launcher);
    query.addBindValue(operation);
    execute(query);
    while (query.next()) {
        checkCancel(cancel);
        const auto request = readWorkspaceRecord(query.value(2).toByteArray());
        if (request.value("id") != project.value("id") || request.value("experiment") != experiment)
            continue;
        const auto id = query.value(0).toString();
        const auto status = query.value(1).toString();
        if (QUuid(id).isNull() || status == "succeeded" || status == "running" || status == "queued")
            return;
        QFile file(checkedPath(root + "/jobs/" + id + "/training-run.json"));
        if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024)
            continue;
        const auto receipt = QJsonDocument::fromJson(file.readAll()).object();
        const auto run = QFileInfo(receipt.value("checkpoints").toString());
        if (!runName.match(run.fileName()).hasMatch() || keyPath(run.absolutePath()) != keyPath(logs)
            || receipt.value("operation") != operation || !receipt.value("resume_signature").isObject())
            continue;
        const auto directory = checkedPath(run.absoluteFilePath());
        const bool sovits = operation == "train_sovits";
        const auto folder = sovits ? QStringLiteral("logs_s2_v5turbo_lora_32") : QStringLiteral("logs_s1_v5turbo/ckpt");
        const auto pattern = sovits ? QStringLiteral("G_233333333333.pth") : QStringLiteral("epoch=*-step=*.ckpt");
        bool found = false;
        for (const auto &checkpoint : QDir(checkedPath(directory + '/' + folder)).entryInfoList({pattern}, QDir::Files | QDir::NoSymLinks)) {
            if (!readableTrainingCheckpoint(checkpoint.absoluteFilePath()))
                continue;
            addFile(plan, "checkpoints/" + folder + '/' + checkpoint.fileName(), checkpoint.absoluteFilePath(), cancel);
            found = true;
        }
        if (!found)
            continue;
        training["receipt"] = fields(receipt, {"operation", "family", "gpu", "batch", "epochs", "sample_count", "resume_signature"});
        plan.manifest["training"] = training;
        return;
    }
}

QMap<QString, qint64> validateManifest(const QJsonObject &manifest, ProjectArchivePreview &preview)
{
    const auto project = manifest.value("project").toObject();
    preview.name = project.value("name").toString().trimmed();
    require(manifest.value("version").toInt() == 1 && !preview.name.isEmpty() && manifest.value("files").isArray()
        && manifest.value("voices").isArray() && manifest.value("outputs").isArray() && manifest.value("missing").isArray(),
        QStringLiteral("项目备份清单无效或版本不受支持。"));
    for (const auto &item : manifest.value("missing").toArray())
        preview.missing.append(safeRelative(item.toString()));
    preview.counts["voices"] = manifest.value("voices").toArray().size();
    QMap<QString, qint64> blobs;
    QSet<QString> paths, directories;
    static const QRegularExpression shaPattern("^[a-f0-9]{64}$");
    const QStringList categories{"raw", "raw_pending", "clips", "annotation", "weights", "references", "results", "training", "checkpoints"};
    for (const auto &value : manifest.value("files").toArray()) {
        const auto row = value.toObject();
        const auto path = safeRelative(row.value("path").toString());
        const auto category = path.section('/', 0, 0);
        const auto key = path.toCaseFolded();
        const auto sha = row.value("sha256").toString();
        const auto size = row.value("size").toInteger(-1);
        require(path.contains('/') && categories.contains(category) && !paths.contains(key) && !directories.contains(key)
            && size >= 0 && size <= std::numeric_limits<qint64>::max() - preview.restoreBytes
            && shaPattern.match(sha).hasMatch() && blobs.value(sha, size) == size,
            QStringLiteral("项目备份存在重复、无效或冲突的文件记录。"));
        auto parent = key.section('/', 0, -2);
        while (!parent.isEmpty()) {
            require(!paths.contains(parent), QStringLiteral("项目备份存在文件和目录重名。"));
            directories.insert(parent);
            parent = parent.contains('/') ? parent.section('/', 0, -2) : QString();
        }
        paths.insert(key);
        ++preview.counts[category];
        preview.restoreBytes += size;
        blobs.insert(sha, size);
    }
    const auto verifyReferences = [&](const QJsonObject &record, const QStringList &keys) {
        for (const auto &field : keys) {
            if (record.contains(field))
                safeRelative(record.value(field).toString());
        }
    };
    verifyReferences(project, folderFields + fileFields);
    QSet<QString> voices;
    for (const auto &value : manifest.value("voices").toArray()) {
        const auto voice = value.toObject();
        const auto id = voice.value("key").toString();
        require(!id.isEmpty() && !voices.contains(id) && !voice.value("name").toString().trimmed().isEmpty(),
                QStringLiteral("备份中的声音预设无效。"));
        voices.insert(id);
        verifyReferences(voice.value("settings").toObject(), fileFields);
    }
    for (const auto &value : manifest.value("outputs").toArray()) {
        const auto output = value.toObject();
        const auto audio = safeRelative(output.value("audio").toString());
        require(audio.startsWith("results/") && paths.contains(audio.toCaseFolded()),
            QStringLiteral("备份中的成品引用无效。"));
    }
    return blobs;
}

struct Archive {
    QJsonObject manifest;
    ProjectArchivePreview preview;
    QMap<QString, qint64> blobs;
};

Archive readArchive(QFile &file)
{
    require(file.open(QIODevice::ReadOnly) && file.read(magic.size()) == magic, QStringLiteral("无法读取项目备份包。"));
    const auto length = file.read(8);
    require(length.size() == 8, QStringLiteral("项目备份包不完整。"));
    const auto size = qFromLittleEndian<quint64>(length.constData());
    require(size > 0 && size <= manifestLimit, QStringLiteral("项目备份清单大小无效。"));
    const auto bytes = file.read(size);
    require(quint64(bytes.size()) == size, QStringLiteral("项目备份清单不完整。"));
    Archive archive;
    archive.manifest = QJsonDocument::fromJson(bytes).object();
    archive.blobs = validateManifest(archive.manifest, archive.preview);
    archive.preview.manifestDigest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    auto remaining = file.size() - file.pos();
    for (const auto blob : archive.blobs) {
        require(blob <= remaining, QStringLiteral("项目备份文件不完整。"));
        remaining -= blob;
    }
    require(remaining == 0, QStringLiteral("项目备份的文件总长度与清单不符。"));
    archive.preview.archiveBytes = file.size();
    return archive;
}

void checkSpace(const QString &directory, qint64 bytes)
{
    const QStorageInfo storage(directory);
    require(storage.isReady() && !storage.isReadOnly() && storage.bytesAvailable() >= bytes,
        QStringLiteral("目标磁盘的可用空间不足或磁盘不可写。"));
}

void rewriteAnnotation(const QString &path, const QString &clips, const std::atomic_bool &cancel)
{
    QFile input(path);
    if (!input.exists() || clips.isEmpty())
        return;
    require(input.open(QIODevice::ReadOnly), QStringLiteral("无法读取备份中的标注。"));
    QSaveFile output(path);
    require(output.open(QIODevice::WriteOnly), QStringLiteral("无法更新恢复后的标注路径。"));
    bool first = true;
    while (!input.atEnd()) {
        checkCancel(cancel);
        auto line = input.readLine();
        require(!line.isEmpty(), QStringLiteral("读取备份标注时发生错误。"));
        if (first && line.startsWith("\xef\xbb\xbf"))
            line.remove(0, 3);
        first = false;
        const auto separator = line.indexOf('|');
        if (separator >= 0) {
            const auto original = QDir::fromNativeSeparators(QString::fromUtf8(line.left(separator)));
            const auto filename = QFileInfo(original).fileName();
            require(!filename.isEmpty() && filename.endsWith(".wav", Qt::CaseInsensitive),
                QStringLiteral("标注中的切片文件名无效。"));
            line = beneath(clips, filename).toUtf8() + line.mid(separator);
        }
        require(output.write(line) == line.size(), QStringLiteral("无法更新恢复后的标注路径。"));
    }
    input.close();
    require(output.commit(), QStringLiteral("无法保存恢复后的标注。"));
}

void copyTrainingFolder(const QString &source, const QString &destination, const std::atomic_bool &cancel)
{
    const auto absolute = checkedPath(source);
    require(QFileInfo(absolute).isDir(), QStringLiteral("备份缺少训练产物或检查点目录。"));
    QDirIterator files(absolute, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        checkCancel(cancel);
        const auto name = files.next();
        QFile input(checkedPath(name));
        const auto target = beneath(destination, QDir(absolute).relativeFilePath(name));
        require(QDir().mkpath(QFileInfo(target).absolutePath()), QStringLiteral("无法创建目标训练目录。"));
        QFile output(target);
        require(input.open(QIODevice::ReadOnly) && output.open(QIODevice::WriteOnly | QIODevice::NewOnly),
            QStringLiteral("无法复制训练文件：%1").arg(name));
        transfer(input, &output, input.size(), cancel);
        require(output.flush(), output.errorString());
    }
}

QJsonObject restorePaths(QJsonObject record, const QString &destination, const QStringList &keys)
{
    for (const auto &key : keys) {
        if (record.contains(key))
            record[key] = beneath(destination, record.value(key).toString());
    }
    return record;
}

}

ProjectArchivePlan planProjectArchive(const QString &root, const QJsonObject &project, bool includeOutputs, bool includeTraining,
                                     const std::atomic_bool &cancel)
{
    const auto projectId = project.value("id").toString();
    const auto directory = project.value("directory").toString();
    require(!projectId.isEmpty() && within(directory, root + "/projects"), QStringLiteral("找不到当前训练项目目录。"));
    ProjectArchivePlan plan{{{"version", 1}, {"files", QJsonArray()}, {"missing", QJsonArray()}}, {}, {}};
    auto state = fields(project, projectFields);
    for (const auto &key : folderFields) {
        const auto source = project.value(key).toString();
        if (source.isEmpty())
            continue;
        require(within(source, directory), QStringLiteral("项目素材目录位于项目之外。"));
        const auto names = addFolder(plan, key, source, cancel);
        state[key] = key;
        if (key != "clips")
            continue;
        auto ids = state.value("clip_ids").toObject();
        for (const auto &name : names) {
            if (!ids.value(name).toString().isEmpty())
                continue;
            const auto anchor = (projectId + '/' + name.toCaseFolded()).toUtf8();
            ids[name] = QString::fromLatin1(QCryptographicHash::hash(anchor, QCryptographicHash::Sha256).toHex());
        }
        auto missing = plan.manifest.value("missing").toArray();
        for (const auto &name : ids.keys()) {
            if (!names.contains(name))
                missing.append(safeRelative(key + '/' + name));
        }
        plan.manifest["missing"] = missing;
        state["clip_ids"] = ids;
    }
    const auto addInputs = [&](QJsonObject &target, const QJsonObject &source, const QString &owner) {
        for (const auto &key : fileFields) {
            const auto original = source.value(key).toString();
            if (original.isEmpty())
                continue;
            const auto category = key == "annotation" ? key : key == "reference" ? QStringLiteral("references") : QStringLiteral("weights");
            const auto path = category + '/' + owner + '/' + key + '/' + QFileInfo(original).fileName();
            addFile(plan, path, original, cancel);
            target[key] = path;
        }
    };
    addInputs(state, project, "project");
    plan.manifest["project"] = state;

    const auto connection = QUuid::createUuid().toString(QUuid::Id128);
    const auto release = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    const auto db = connectArchiveDatabase(connection, root, true);
    QSqlQuery query(db);
    query.prepare("SELECT id,name,settings FROM voices WHERE json_valid(CAST(settings AS TEXT)) "
                  "AND json_extract(CAST(settings AS TEXT),'$.project_id')=? ORDER BY id");
    query.addBindValue(projectId);
    execute(query);
    QJsonArray voices, outputs;
    QSet<QString> voiceIds;
    while (query.next()) {
        const auto id = query.value(0).toString();
        const auto source = readWorkspaceRecord(query.value(2).toByteArray());
        auto settings = fields(source, voiceFields);
        const auto name = query.value(1).toString();
        settings["name"] = name;
        addInputs(settings, source, "voice-" + QString::number(voices.size() + 1));
        voices.append(QJsonObject{{"key", id}, {"name", name}, {"settings", settings}});
        voiceIds.insert(id);
    }
    query.finish();
    plan.manifest["voices"] = voices;
    if (includeOutputs) {
        query.prepare("SELECT created,request,result FROM jobs WHERE operation='synthesize' AND state='succeeded' ORDER BY rowid");
        execute(query);
        int number = 0;
        while (query.next()) {
            checkCancel(cancel);
            const auto request = QJsonDocument::fromJson(query.value(1).toByteArray()).object();
            const auto voice = request.value("voice_id").toString();
            if (request.value("project_id").toString(request.value("id").toString()) != projectId && !voiceIds.contains(voice))
                continue;
            const auto source = readWorkspaceRecord(query.value(1).toByteArray());
            const auto result = readWorkspaceResult(query.value(2).toByteArray(), source);
            const auto audio = result.value("audio").toString();
            if (audio.isEmpty())
                continue;
            const auto path = QStringLiteral("results/%1/%2").arg(++number).arg(QFileInfo(audio).fileName());
            const auto before = plan.manifest.value("files").toArray().size();
            addFile(plan, path, audio, cancel);
            if (plan.manifest.value("files").toArray().size() == before)
                continue;
            auto options = fields(source, voiceFields + QStringList{"text", "language"});
            outputs.append(QJsonObject{{"created", query.value(0).toString()}, {"voice", voice}, {"audio", path},
                {"request", options}, {"result", fields(result, {"seed", "sha256", "bytes", "duration"})}});
        }
    }
    plan.manifest["outputs"] = outputs;
    query.finish();
    if (includeTraining)
        addTrainingFiles(plan, query, root, project, cancel);
    return plan;
}

ProjectArchivePreview projectArchivePreview(const ProjectArchivePlan &plan)
{
    ProjectArchivePreview preview;
    const auto blobs = validateManifest(plan.manifest, preview);
    const auto metadata = json(plan.manifest);
    require(metadata.size() <= manifestLimit && preview.restoreBytes <= std::numeric_limits<qint64>::max() - headerSize - metadata.size(),
        QStringLiteral("项目备份清单或文件过大。"));
    preview.archiveBytes = headerSize + metadata.size();
    for (const auto bytes : blobs)
        preview.archiveBytes += bytes;
    return preview;
}

ProjectArchivePreview inspectProjectArchive(const QString &path)
{
    QFile file(checkedPath(path));
    return readArchive(file).preview;
}

void writeProjectArchive(const QString &path, const ProjectArchivePlan &plan, const std::atomic_bool &cancel)
{
    checkCancel(cancel);
    const auto expected = projectArchivePreview(plan);
    const auto destination = checkedPath(path);
    require(!plan.inputPaths.contains(keyPath(destination)), QStringLiteral("请选择项目素材之外的备份文件位置。"));
    checkSpace(QFileInfo(destination).absolutePath(), expected.archiveBytes);
    ProjectArchivePreview preview;
    const auto blobs = validateManifest(plan.manifest, preview);
    QSaveFile output(destination);
    require(output.open(QIODevice::WriteOnly), output.errorString());
    const auto bytes = json(plan.manifest);
    QByteArray header = magic;
    header.resize(headerSize);
    qToLittleEndian<quint64>(bytes.size(), header.data() + magic.size());
    require(output.write(header) == header.size() && output.write(bytes) == bytes.size(), output.errorString());
    for (auto blob = blobs.cbegin(); blob != blobs.cend(); ++blob) {
        QFile input(checkedPath(plan.sources.value(blob.key())));
        require(input.open(QIODevice::ReadOnly) && input.size() == blob.value(), QStringLiteral("备份素材已移动或发生变化。"));
        require(transfer(input, &output, blob.value(), cancel) == blob.key() && input.size() == blob.value(),
            QStringLiteral("备份素材在读取期间发生变化。"));
    }
    checkCancel(cancel);
    require(output.commit(), output.errorString());
}

QJsonObject restoreProjectArchive(const QString &root, const QString &path, const QByteArray &manifestDigest,
                                  const std::atomic_bool &cancel)
{
    checkCancel(cancel);
    QFile input(checkedPath(path));
    const auto archive = readArchive(input);
    require(archive.preview.manifestDigest == manifestDigest, QStringLiteral("备份包已变化，请重新预览。"));
    const auto projects = checkedPath(root + "/projects");
    require(QDir().mkpath(projects), QStringLiteral("无法创建项目目录。"));
    checkSpace(projects, archive.preview.restoreBytes);
    QTemporaryDir staging(projects + "/.restore-XXXXXX");
    require(staging.isValid(), QStringLiteral("无法创建恢复暂存目录。"));
    const auto stage = checkedPath(staging.path());
    const auto identifier = QUuid::createUuid().toString(QUuid::Id128);
    const auto destination = beneath(projects, identifier);
    QMap<QString, QStringList> targets;
    for (const auto &entry : archive.manifest.value("files").toArray()) {
        const auto row = entry.toObject();
        targets[row.value("sha256").toString()].append(row.value("path").toString());
    }
    for (auto blob = archive.blobs.cbegin(); blob != archive.blobs.cend(); ++blob) {
        checkCancel(cancel);
        const auto files = targets.value(blob.key());
        const auto first = beneath(stage, files.first());
        require(QDir().mkpath(QFileInfo(first).absolutePath()), QStringLiteral("无法恢复项目文件夹。"));
        QFile output(first);
        require(output.open(QIODevice::WriteOnly | QIODevice::NewOnly), output.errorString());
        require(transfer(input, &output, blob.value(), cancel) == blob.key() && output.flush(),
            QStringLiteral("项目文件摘要不符或无法写入：%1").arg(files.first()));
        output.close();
        for (qsizetype index = 1; index < files.size(); ++index) {
            checkCancel(cancel);
            const auto next = beneath(stage, files.at(index));
            require(QDir().mkpath(QFileInfo(next).absolutePath()), QStringLiteral("无法恢复项目文件夹。"));
            if (CreateHardLinkW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(next).utf16()),
                    reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(first).utf16()), nullptr))
                continue;
            QFile source(first), copy(next);
            require(source.open(QIODevice::ReadOnly) && copy.open(QIODevice::WriteOnly | QIODevice::NewOnly),
                QStringLiteral("无法写入备份中的共享文件。"));
            transfer(source, &copy, blob.value(), cancel);
            require(copy.flush(), copy.errorString());
        }
    }

    const auto saved = archive.manifest.value("project").toObject();
    auto state = restorePaths(fields(saved, projectFields + folderFields + fileFields), destination, folderFields + fileFields);
    state["id"] = identifier;
    state["directory"] = destination;
    for (const auto &key : folderFields) {
        if (saved.contains(key))
            require(QDir().mkpath(beneath(stage, saved.value(key).toString())), QStringLiteral("无法创建恢复后的素材目录。"));
    }
    const auto annotation = saved.value("annotation").toString();
    if (!annotation.isEmpty())
        rewriteAnnotation(beneath(stage, annotation), state.value("clips").toString(), cancel);
    for (const auto &key : fileFields) {
        const auto relative = saved.value(key).toString();
        if (!relative.isEmpty() && !QFileInfo(beneath(stage, relative)).isFile())
            state.remove(key);
    }
    if (archive.manifest.value("training").isObject()) {
        auto training = archive.manifest.value("training").toObject();
        const auto previousHash = training.take("restored_annotation_sha256").toString();
        QString originalHash;
        for (const auto &item : archive.manifest.value("files").toArray()) {
            const auto entry = item.toObject();
            if (entry.value("path") == annotation) {
                originalHash = entry.value("sha256").toString();
                break;
            }
        }
        if (!previousHash.isEmpty() && previousHash != originalHash)
            training["annotation_changed"] = true;
        if (state.contains("annotation")) {
            QFile labels(beneath(stage, annotation));
            require(labels.open(QIODevice::ReadOnly), labels.errorString());
            training["restored_annotation_sha256"] = transfer(labels, nullptr, labels.size(), cancel);
            if (!training.contains("source_annotation_sha256"))
                training["source_annotation_sha256"] = originalHash;
        }
        state["archived_training"] = training;
        state["training_recovery"] = QStringLiteral("训练资料已随项目恢复。续训前需核对目标整合包和检查点。");
    }

    const auto connection = QUuid::createUuid().toString(QUuid::Id128);
    const auto release = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto db = connectArchiveDatabase(connection, root, false);
    if (!db.transaction())
        throw std::runtime_error(db.lastError().text().toStdString());
    bool published = false;
    auto rollback = qScopeGuard([&] {
        db.rollback();
        if (published)
            QDir(destination).removeRecursively();
    });
    {
        QSqlQuery query(db);
        const auto name = state.value("name").toString();
        query.prepare("INSERT INTO projects(id,name,state) VALUES(?,?,?)");
        query.addBindValue(identifier);
        query.addBindValue(name);
        query.addBindValue(json(storedWorkspacePaths(state)));
        execute(query);
        QMap<QString, QPair<QString, QJsonObject>> restoredVoices;
        for (const auto &value : archive.manifest.value("voices").toArray()) {
            checkCancel(cancel);
            const auto voice = value.toObject();
            const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const auto voiceName = voice.value("name").toString();
            auto options = restorePaths(fields(voice.value("settings").toObject(), voiceFields + fileFields), destination, fileFields);
            options["name"] = voiceName;
            options["project_id"] = identifier;
            query.prepare("INSERT INTO voices(id,name,settings) VALUES(?,?,?)");
            query.addBindValue(id);
            query.addBindValue(voiceName);
            query.addBindValue(json(storedWorkspacePaths(options)));
            execute(query);
            restoredVoices.insert(voice.value("key").toString(), {id, options});
        }
        for (const auto &value : archive.manifest.value("outputs").toArray()) {
            checkCancel(cancel);
            const auto item = value.toObject();
            auto result = fields(item.value("result").toObject(), {"seed", "sha256", "bytes", "duration"});
            result["audio"] = beneath(destination, item.value("audio").toString());
            const auto [voiceId, settings] = restoredVoices.value(item.value("voice").toString());
            auto request = fields(item.value("request").toObject(), voiceFields + QStringList{"text", "language"});
            for (const auto &key : fileFields) {
                if (settings.contains(key))
                    request[key] = settings.value(key);
            }
            request["operation"] = "synthesize";
            request["voice_id"] = voiceId.isNull() ? QStringLiteral("") : voiceId;
            request["project_id"] = identifier;
            query.prepare("INSERT INTO jobs(id,created,launcher,operation,state,request,message,result) "
                          "VALUES(?,?,'','synthesize','succeeded',?,'',?)");
            query.addBindValue(QUuid::createUuid().toString(QUuid::WithoutBraces));
            query.addBindValue(item.value("created").toString(QStringLiteral("")));
            query.addBindValue(json(storedWorkspacePaths(request)));
            query.addBindValue(json(storedWorkspacePaths(result)));
            execute(query);
        }
    }
    checkCancel(cancel);
    require(QDir(projects).rename(QFileInfo(stage).fileName(), identifier),
        QStringLiteral("无法发布已校验的项目目录。"));
    published = true;
    if (!db.commit())
        throw std::runtime_error(db.lastError().text().toStdString());
    rollback.dismiss();
    return state;
}

QJsonObject attachProjectTraining(const QString &root, const QJsonObject &project, const QString &launcher,
                                  const QString &adapter, const std::atomic_bool &cancel)
{
    const auto engine = engineRoot(launcher);
    const auto directory = checkedPath(project.value("directory").toString());
    require(within(directory, root + "/projects") && project.contains("annotation") && project.contains("clips"),
        QStringLiteral("当前项目缺少已恢复的标注或切片。"));
    const auto training = project.value("archived_training").toObject();
    require(!training.value("annotation_changed").toBool(), QStringLiteral("标注在重新备份前已变更，请重新准备训练数据。"));
    require(training.contains("source_annotation_sha256") && training.contains("restored_annotation_sha256"),
        QStringLiteral("备份缺少完整训练资料，请重新准备数据。"));
    const auto receipt = training.value("receipt").toObject();
    if (!receipt.isEmpty()) {
        const auto expected = project.value("sovits").toString().isEmpty() ? QStringLiteral("train_sovits") : QStringLiteral("train_gpt");
        require(receipt.value("operation") == expected && !project.contains("gpt"),
                QStringLiteral("检查点与项目当前训练阶段不一致。"));
    }
    const auto logs = checkedPath(engine + "/logs");
    const auto jobs = checkedPath(root + "/jobs");
    require(QDir().mkpath(logs) && QDir().mkpath(jobs), QStringLiteral("无法建立训练资料的目标目录。"));
    QTemporaryDir verifier(jobs + "/.verify-training-XXXXXX");
    require(verifier.isValid(), QStringLiteral("无法创建训练校验目录。"));
    QStringList created;
    auto cleanup = qScopeGuard([&] {
        for (const auto &folder : created)
            QDir(folder).removeRecursively();
    });
    const auto allocate = [&](const QString &parent, const QString &name) {
        const auto path = beneath(parent, name);
        require(QDir(parent).mkdir(name), QStringLiteral("无法创建独立的训练资料目录。"));
        created.append(path);
        return path;
    };
    const auto experiment = "ez_" + QUuid::createUuid().toString(QUuid::Id128);
    const auto dataset = allocate(logs, experiment);
    copyTrainingFolder(beneath(directory, "training"), dataset, cancel);
    QJsonObject request{
        {"engine", engine}, {"data", root}, {"project", directory}, {"source", project.value("clips")},
        {"annotation", project.value("annotation")}, {"family", project.value("family")}, {"dataset", dataset},
        {"source_annotation_sha256", training.value("source_annotation_sha256")},
        {"restored_annotation_sha256", training.value("restored_annotation_sha256")},
    };
    QString jobId;
    if (!receipt.isEmpty()) {
        const auto run = allocate(logs, "ez_" + QUuid::createUuid().toString(QUuid::Id128));
        copyTrainingFolder(beneath(directory, "checkpoints"), run, cancel);
        jobId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        allocate(jobs, jobId);
        request["receipt"] = receipt;
        request["checkpoints"] = run;
        request["job_id"] = jobId;
    }
    const auto verified = checkProjectTraining(engine, adapter, verifier.path(), request, cancel);
    const auto count = verified.value("sample_count").toInt();
    const auto epoch = verified.value("resume_epoch").toInt();
    require(count >= 2 && (receipt.isEmpty() || epoch > 0), QStringLiteral("目标整合包未确认训练资料可用。"));
    checkCancel(cancel);
    auto state = project;
    state["experiment"] = experiment;
    state["engine"] = launcher;
    state["dataset"] = dataset;
    state["sampleCount"] = count;
    state.remove("training_recovery");
    state.remove("pending");
    state.remove("restored_resume_epoch");
    if (!jobId.isEmpty()) {
        state["training_settings"] = fields(receipt, {"gpu", "batch", "epochs"});
        state["restored_resume_epoch"] = epoch;
    }
    const auto connection = QUuid::createUuid().toString(QUuid::Id128);
    const auto release = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto db = connectArchiveDatabase(connection, root, false);
    if (!db.transaction())
        throw std::runtime_error(db.lastError().text().toStdString());
    auto rollback = qScopeGuard([&] { db.rollback(); });
    {
        QSqlQuery query(db);
        query.prepare("UPDATE projects SET state=? WHERE id=?");
        query.addBindValue(json(storedWorkspacePaths(state)));
        query.addBindValue(state.value("id").toString());
        execute(query);
        require(query.numRowsAffected() == 1, QStringLiteral("当前项目已不存在。"));
        if (!jobId.isEmpty()) {
            auto snapshot = fields(receipt, {"operation", "family", "gpu", "batch", "epochs"});
            for (const QString &key : {QStringLiteral("id"), QStringLiteral("annotation"), QStringLiteral("engine"),
                                      QStringLiteral("experiment"), QStringLiteral("dataset")})
                snapshot[key] = state.value(key);
            snapshot["source"] = state.value("clips");
            snapshot["project"] = directory;
            query.prepare("INSERT INTO jobs(id,created,launcher,operation,state,request,message,result) VALUES(?,?,?,?,'interrupted',?,?,'{}')");
            query.addBindValue(jobId);
            query.addBindValue(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
            query.addBindValue(launcher);
            query.addBindValue(receipt.value("operation").toString());
            query.addBindValue(json(storedWorkspacePaths(snapshot)));
            query.addBindValue(QStringLiteral("从项目备份恢复的训练检查点。"));
            execute(query);
        }
    }
    if (!db.commit())
        throw std::runtime_error(db.lastError().text().toStdString());
    rollback.dismiss();
    cleanup.dismiss();
    return state;
}

}
