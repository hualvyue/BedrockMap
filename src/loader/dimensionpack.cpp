#include "loader/dimensionpack.h"

#include <QtCore/private/qzipwriter_p.h>

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <span>
#include <utility>

#include "bedrock_level.h"
#include "io/documentio.h"
#include "nbt.h"

namespace {
    QString writeTextFile(const QString& path, const QByteArray& bytes) {
        return io::DocumentIo::writeBytes(QUrl::fromLocalFile(path), bytes);
    }

    QByteArray readTextFile(const QString& path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return {};
        return file.readAll();
    }
}  // namespace

namespace dimensionpack {
    QString packRoot(const QString& worldRoot) {
        return QDir(worldRoot).filePath(QStringLiteral("behavior_packs/%1").arg(QString::fromLatin1(PACK_DIR)));
    }

    QString sanitizeName(const QString& input) {
        QString cleaned = input.toLower();
        cleaned.replace(QRegularExpression(QStringLiteral("[^a-z0-9_]+")), QStringLiteral("_"));
        cleaned.remove(QRegularExpression(QStringLiteral("^_+|_+$")));
        if (cleaned.isEmpty()) return QStringLiteral("custom");
        if (cleaned.size() > 48) cleaned = cleaned.left(48);
        return cleaned;
    }

    QString makeIdentifier(const QString& displayName, const std::unordered_map<std::string, int>& table) {
        const QString base = QString::fromLatin1(IDENTIFIER_PREFIX) + sanitizeName(displayName);
        QString candidate = base;
        for (int suffix = 2; table.count(candidate.toStdString()) > 0; ++suffix) candidate = QStringLiteral("%1_%2").arg(base).arg(suffix);
        return candidate;
    }

    int allocateDimensionId(const std::unordered_map<std::string, int>& table) {
        QSet<int> used;
        for (const auto& [name, id] : table) used.insert(id);
        for (int id = 3; id < 1000000; ++id) {
            if (id == 21) continue;  // Reserved on some Bedrock variants.
            if (!used.contains(id)) return id;
        }
        return 0;
    }

    std::unordered_map<std::string, int> readDimensionTable(bl::bedrock_level& level) {
        std::unordered_map<std::string, int> result;
        if (!level.is_open() || !level.db()) return result;
        std::string value;
        const auto status = level.db()->Get(leveldb::ReadOptions(), bl::bedrock_level::CUSTOM_DIM_TABLE_KEY, &value);
        if (!status.ok()) return result;
        const auto parsed = bl::nbt::parse_one(std::span<const byte_t>(value.data(), value.size()));
        if (!parsed || parsed.consumed_length != value.size()) {
            delete parsed.root;
            return result;
        }
        if (auto* entries = dynamic_cast<bl::nbt::compound_tag*>(parsed.root->get("entries"))) {
            for (const auto& [name, tag] : entries->value) {
                if (auto* int_tag = dynamic_cast<bl::nbt::int_tag*>(tag)) result[name] = int_tag->value;
            }
        }
        delete parsed.root;
        return result;
    }

    std::string encodeDimensionTable(const std::unordered_map<std::string, int>& table) {
        bl::nbt::compound_tag root("");
        auto* entries = new bl::nbt::compound_tag("entries");
        for (const auto& [name, id] : table) entries->put(new bl::nbt::int_tag(name, id));
        root.put(entries);
        return root.serialize();
    }

    QByteArray manifestJson() {
        QJsonObject header;
        header.insert(QStringLiteral("name"), QStringLiteral("BedrockMap Dimensions"));
        header.insert(QStringLiteral("description"), QStringLiteral("Universal custom dimension declarations by BedrockMap"));
        header.insert(QStringLiteral("uuid"), QString::fromLatin1(PACK_UUID));
        header.insert(QStringLiteral("version"), QJsonArray{1, 0, 0});
        header.insert(QStringLiteral("min_engine_version"), QJsonArray{1, 26, 50});

        QJsonObject module;
        module.insert(QStringLiteral("type"), QStringLiteral("data"));
        module.insert(QStringLiteral("uuid"), QStringLiteral("c2e8a4f7-91b3-4d60-8f5a-3e7d9b1c6a42"));
        module.insert(QStringLiteral("version"), QJsonArray{1, 0, 0});

        QJsonObject root;
        root.insert(QStringLiteral("format_version"), 2);
        root.insert(QStringLiteral("header"), header);
        root.insert(QStringLiteral("modules"), QJsonArray{module});
        return QJsonDocument(root).toJson(QJsonDocument::Indented);
    }

    QByteArray declarationJson(const QString& identifier) {
        QJsonObject description;
        description.insert(QStringLiteral("identifier"), identifier);

        QJsonObject generation;
        generation.insert(QStringLiteral("generator_type"), QStringLiteral("void"));

        QJsonObject height;
        height.insert(QStringLiteral("min_y"), -64);
        height.insert(QStringLiteral("height_range"), 384);

        QJsonObject biome;
        biome.insert(QStringLiteral("biome"), QStringLiteral("minecraft:plains"));

        QJsonObject components;
        components.insert(QStringLiteral("minecraft:generation"), generation);
        components.insert(QStringLiteral("minecraft:dimension_height"), height);
        components.insert(QStringLiteral("minecraft:default_biome"), biome);

        QJsonObject dimension;
        dimension.insert(QStringLiteral("description"), description);
        dimension.insert(QStringLiteral("components"), components);

        QJsonObject root;
        root.insert(QStringLiteral("format_version"), QStringLiteral("1.26.50"));
        root.insert(QStringLiteral("minecraft:dimension"), dimension);
        return QJsonDocument(root).toJson(QJsonDocument::Indented);
    }

    QString installPack(const QString& worldRoot) {
        if (worldRoot.isEmpty()) return QStringLiteral("The world path is unavailable.");
        const QString root = packRoot(worldRoot);
        QDir().mkpath(QDir(root).filePath(QStringLiteral("dimensions")));

        const QString manifestPath = QDir(root).filePath(QStringLiteral("manifest.json"));
        const QString error = writeTextFile(manifestPath, manifestJson());
        if (!error.isEmpty()) return error;

        const QString enabledPath = QDir(worldRoot).filePath(QStringLiteral("world_behavior_packs.json"));
        QJsonArray packs;
        const QByteArray existing = readTextFile(enabledPath);
        if (!existing.isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(existing);
            if (doc.isArray()) packs = doc.array();
        }
        bool found = false;
        for (const auto& value : packs) {
            if (value.isObject() && value.toObject().value(QStringLiteral("pack_id")).toString() == QString::fromLatin1(PACK_UUID))
                found = true;
        }
        if (!found) {
            QJsonObject entry;
            entry.insert(QStringLiteral("pack_id"), QString::fromLatin1(PACK_UUID));
            entry.insert(QStringLiteral("version"), QJsonArray{1, 0, 0});
            packs.append(entry);
            const QString enabledError = writeTextFile(enabledPath, QJsonDocument(packs).toJson(QJsonDocument::Indented));
            if (!enabledError.isEmpty()) return enabledError;
        }
        return {};
    }

    QString writeDeclaration(const QString& worldRoot, const QString& identifier) {
        const QString error = installPack(worldRoot);
        if (!error.isEmpty()) return error;
        const QString path = QDir(packRoot(worldRoot)).filePath(QStringLiteral("dimensions/%1.json").arg(sanitizeName(identifier)));
        return writeTextFile(path, declarationJson(identifier));
    }

    QString exportMcpack(const QString& worldRoot, const QUrl& destination) {
        const QString root = packRoot(worldRoot);
        if (!QFileInfo::exists(QDir(root).filePath(QStringLiteral("manifest.json")))) {
            const QString error = installPack(worldRoot);
            if (!error.isEmpty()) return error;
        }
        QByteArray archive_bytes;
        QBuffer buffer(&archive_bytes);
        if (!buffer.open(QIODevice::WriteOnly)) return buffer.errorString();
        QZipWriter writer(&buffer);
        writer.setCompressionPolicy(QZipWriter::AutoCompress);

        const auto addFile = [&](const QString& relative, const QString& absolute) -> QString {
            QFile src(absolute);
            if (!src.open(QIODevice::ReadOnly)) return src.errorString();
            writer.addFile(relative, src.readAll());
            return writer.status() == QZipWriter::NoError ? QString() : QStringLiteral("ZIP write failed.");
        };

        QString error = addFile(QStringLiteral("manifest.json"), QDir(root).filePath(QStringLiteral("manifest.json")));
        if (error.isEmpty()) {
            const QString declarations_dir = QDir(root).filePath(QStringLiteral("dimensions"));
            const QStringList declarations = QDir(declarations_dir).entryList(QStringList{QStringLiteral("*.json")}, QDir::Files);
            for (const auto& name : declarations) {
                error = addFile(QStringLiteral("dimensions/%1").arg(name), QDir(declarations_dir).filePath(name));
                if (!error.isEmpty()) break;
            }
        }
        writer.close();
        buffer.close();
        if (error.isEmpty() && writer.status() != QZipWriter::NoError) error = QStringLiteral("ZIP write failed.");
        if (!error.isEmpty()) return error;
        return io::DocumentIo::writeBytes(destination, archive_bytes);
    }
}  // namespace dimensionpack
