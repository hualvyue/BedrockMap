#ifndef BEDROCKMAP_DIMENSIONBUNDLE_H
#define BEDROCKMAP_DIMENSIONBUNDLE_H

#include <QByteArray>
#include <QString>
#include <optional>

/// Portable payload for exporting or copying a whole dimension between worlds.
/// Wraps an ExportedRegion blob with the metadata needed to register it as a
/// third-party custom dimension in the target world.
struct DimensionBundle {
    static constexpr quint32 kMagic = 0x424D444D;  // "BMDM"
    static constexpr quint32 kVersion = 1;

    QString sourceWorldName;
    QString sourceDimensionName;
    qint32 sourceDimensionId{0};
    QString displayName;
    qint32 minChunkX{0};
    qint32 minChunkZ{0};
    qint32 maxChunkX{0};
    qint32 maxChunkZ{0};
    QByteArray payload;  // ExportedRegion::serialize() output

    [[nodiscard]] QByteArray serialize() const;
    [[nodiscard]] static std::optional<DimensionBundle> deserialize(const QByteArray& data);
};

#endif  // BEDROCKMAP_DIMENSIONBUNDLE_H
