#ifndef BEDROCKMAP_DIMENSIONPACK_H
#define BEDROCKMAP_DIMENSIONPACK_H

#include <QByteArray>
#include <QString>
#include <QUrl>
#include <string>
#include <unordered_map>

namespace bl {
    class bedrock_level;
}  // namespace bl

/// Universal behavior pack + DimensionNameIdTable helpers for international
/// Bedrock Edition custom dimensions.
///
/// One fixed-UUID behavior pack is installed per world. Each imported dimension
/// adds a declaration file under that pack's dimensions/ directory and one
/// entry in the LevelDB "DimensionNameIdTable" record, so adding dimensions
/// never requires reinstalling the pack.
namespace dimensionpack {
    inline constexpr char PACK_UUID[] = "7f3c2b91-5e4a-4c8d-9a12-6b0e8d4f2c31";
    inline constexpr char PACK_DIR[] = "bedrockmap_dimensions";
    inline constexpr char IDENTIFIER_PREFIX[] = "bedrockmap:";

    [[nodiscard]] QString packRoot(const QString& worldRoot);
    [[nodiscard]] QString sanitizeName(const QString& input);
    [[nodiscard]] QString makeIdentifier(const QString& displayName, const std::unordered_map<std::string, int>& table);
    [[nodiscard]] int allocateDimensionId(const std::unordered_map<std::string, int>& table);
    [[nodiscard]] std::unordered_map<std::string, int> readDimensionTable(bl::bedrock_level& level);
    [[nodiscard]] std::string encodeDimensionTable(const std::unordered_map<std::string, int>& table);
    [[nodiscard]] QByteArray manifestJson();
    [[nodiscard]] QByteArray declarationJson(const QString& identifier);
    /// Empty string on success, otherwise a user-facing error.
    [[nodiscard]] QString installPack(const QString& worldRoot);
    [[nodiscard]] QString writeDeclaration(const QString& worldRoot, const QString& identifier);
    [[nodiscard]] QString exportMcpack(const QString& worldRoot, const QUrl& destination);
}  // namespace dimensionpack

#endif  // BEDROCKMAP_DIMENSIONPACK_H
