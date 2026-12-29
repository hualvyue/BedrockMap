#include "base/dimensionbundle.h"

#include <QDataStream>
#include <QIODevice>

QByteArray DimensionBundle::serialize() const {
    QByteArray out;
    QDataStream stream(&out, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream << kMagic << kVersion << sourceWorldName << sourceDimensionName << sourceDimensionId << displayName << minChunkX << minChunkZ
           << maxChunkX << maxChunkZ << payload;
    return out;
}

std::optional<DimensionBundle> DimensionBundle::deserialize(const QByteArray& data) {
    if (data.size() < 8) return std::nullopt;
    QDataStream stream(data);
    stream.setByteOrder(QDataStream::LittleEndian);
    quint32 magic = 0;
    quint32 version = 0;
    stream >> magic >> version;
    if (magic != kMagic || version != kVersion) return std::nullopt;

    DimensionBundle bundle;
    stream >> bundle.sourceWorldName >> bundle.sourceDimensionName >> bundle.sourceDimensionId >> bundle.displayName >> bundle.minChunkX >>
        bundle.minChunkZ >> bundle.maxChunkX >> bundle.maxChunkZ >> bundle.payload;
    if (stream.status() != QDataStream::Ok || bundle.payload.isEmpty()) return std::nullopt;
    return bundle;
}
