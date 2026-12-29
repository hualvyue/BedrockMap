#include "controller/mapcontroller.h"

#include <QClipboard>
#include <QColor>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStringList>
#include <QtConcurrent>
#include <algorithm>
#include <climits>
#include <cmath>
#include <exception>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/appcontext.h"
#include "base/binaryclipboard.h"
#include "base/dimensionbundle.h"
#include "bedrock_key.h"
#include "color.h"
#include "io/documentio.h"
#include "loader/asynclevelloader.h"
#include "loader/chunkoperator.h"
#include "loader/dimensionpack.h"
#include "loader/exportedregion.h"
#include "loguru/loguru.hpp"
#include "magic-enum/magic_enum.hpp"
#include "model/chunkarea.h"
#include "model/mapfilteroptions.h"
#include "render/oblique.h"

namespace {
    struct RegionFootprint {
        QRect bounds;
        qsizetype chunks{0};
        int rects{0};
    };

    RegionFootprint regionFootprint(const QRegion& region) {
        RegionFootprint result{region.boundingRect(), 0, static_cast<int>(region.rectCount())};
        for (const auto& rect : region) result.chunks += static_cast<qsizetype>(rect.width()) * rect.height();
        return result;
    }

    struct MapOperationLogResult {
        std::size_t affected_regions{0};
        qsizetype clipboard_bytes{0};
    };

    void logMapOperation(loguru::Verbosity verbosity, const char* state, const QString& action, int dimension, const QRegion& region,
                         int dirty_deleted, int dirty_modified, const MapOperationLogResult* result = nullptr) {
        const auto footprint = regionFootprint(region);
        if (!result) {
            VLOG_F(verbosity,
                   "Map operation %s: action=%s, dimension=%d, chunks=%lld, rects=%d, bounds=(%d, %d)-(%d, %d), "
                   "dirtyDeleted=%d, dirtyModified=%d",
                   state, action.toStdString().c_str(), dimension, static_cast<long long>(footprint.chunks), footprint.rects,
                   footprint.bounds.left(), footprint.bounds.top(), footprint.bounds.right(), footprint.bounds.bottom(), dirty_deleted,
                   dirty_modified);
            return;
        }
        VLOG_F(verbosity,
               "Map operation %s: action=%s, dimension=%d, chunks=%lld, rects=%d, bounds=(%d, %d)-(%d, %d), "
               "affectedRegions=%llu, clipboardBytes=%lld, dirtyDeleted=%d, dirtyModified=%d",
               state, action.toStdString().c_str(), dimension, static_cast<long long>(footprint.chunks), footprint.rects,
               footprint.bounds.left(), footprint.bounds.top(), footprint.bounds.right(), footprint.bounds.bottom(),
               static_cast<unsigned long long>(result->affected_regions), static_cast<long long>(result->clipboard_bytes), dirty_deleted,
               dirty_modified);
    }

}  // namespace

MapController::MapController(MapViewState& map_view_state, AppContext& context, QObject* parent)
    : QObject(parent), map_view_state_(map_view_state), context_(context), region_import_(this) {
    connect(&operation_watcher_, &QFutureWatcher<SelectionOperationResult>::finished, this, &MapController::finishSelectionOperation);
    connect(&region_import_, &RegionImportController::failed, this, &MapController::operationFailed);
    connect(&map_view_state_, &MapViewState::dimChanged, this, [this] { emit dimensionChanged(); });
    connect(&map_view_state_, &MapViewState::viewChanged, this, &MapController::stateChanged);
    connect(&map_view_state_, &MapViewState::selectionChanged, this, &MapController::selectionChanged);
}

MapController::~MapController() { waitForOperation(); }

int MapController::dimension() const { return map_view_state_.dim(); }

void MapController::setObliqueView(bool enabled) {
    if (enabled == obliqueView() || operationRunning() || region_import_.active() || region_import_.loading()) return;
    cancelSelectionDrag();
    map_view_state_.setObliqueView(enabled);
    applyZoomLimits();
    emit stateChanged();
}

int MapController::layer() const { return static_cast<int>(map_view_state_.options().layer); }

bool MapController::transparentVoid() const { return loader_ && loader_->transparentVoid(); }

void MapController::setTransparentVoid(bool enabled) {
    if (!loader_ || loader_->transparentVoid() == enabled) return;
    loader_->setTransparentVoid(enabled);
    // Quick terrain tiles retain void heights, so switching only needs a redraw.
    emit transparentVoidChanged();
    emit stateChanged();
}

MapCameraState MapController::cameraState() const { return map_view_state_.cameraState(); }

MapExportEntry MapController::exportEntry(int area, bool outline) const {
    MapExportEntry entry;
    const auto camera = map_view_state_.cameraState();
    entry.content = {dimension(),
                     static_cast<MapLayer>(layer()),
                     camera.oblique ? TerrainProjection::Oblique : TerrainProjection::TopDown,
                     loader_->filter(),
                     transparentVoid(),
                     outline};
    if (area == 0)
        entry.area =
            MapExportArea::viewport(camera.center, map_view_state_.viewportSize(), camera.pixelsPerChunk, entry.content.projection);
    else if (area == 1)
        entry.area = MapExportArea::selection(map_view_state_.selection().region());
    return entry;
}

QSize MapController::screenshotSize(int area, int pixelsPerChunk) const {
    if (!loader_ || area < 0 || area > 2 || (area == 1 && rectangularSelection().isEmpty())) return {};
    MapExportJob plan;
    plan.output.pixelsPerChunk = pixelsPerChunk;
    return plan.imageSize(*loader_, exportEntry(area, false));
}

bool MapController::startPngExport(int area, const MapOutputConfig& output, bool outline, ExportJob job) {
    if (output.tiled()) return false;
    if (!job || !loader_ || area < 0 || area > 2 || operationRunning() || region_import_.active() || region_import_.loading()) return false;
    if (area == 1 && rectangularSelection().isEmpty()) return false;
    MapExportJob plan;
    plan.style = settings().renderStyle;
    plan.execution = {settings().threadCount, settings().gpuTileSnapshotCacheSizeMB};
    plan.output = output;
    plan.maps.push_back(exportEntry(area, outline));
    std::vector<MapExportRequest> requests;
    if (!plan.prepare(*loader_, requests).isEmpty()) return false;
    const auto& chunks = requests.front().sourceChunks;
    export_progress_ = std::make_shared<MapExportProgress>();
    const bool started = startRegionOperation(
        tr("Exporting PNG…"),
        [job = std::move(job), plan = std::move(plan), progress = export_progress_](AsyncLevelLoader& loader, const QRegion&, int) {
            const QString error = job(loader, plan, *progress);
            return SelectionOperationResult::status(error.isEmpty(), error);
        },
        chunks, dimension(), QStringLiteral("map_png"));
    if (!started) export_progress_.reset();
    return started;
}

double MapController::mapExportProgress() const { return export_progress_ ? export_progress_->percent.load() : 0.0; }

void MapController::cancelMapExport() {
    if (export_progress_) export_progress_->canceled = true;
}

bool MapController::hasSelection() const { return !map_view_state_.selection().isEmpty(); }

int MapController::selectionMode() const { return static_cast<int>(map_view_state_.selection().mode()); }

int MapController::selectionChunkCount() const { return map_view_state_.selection().chunkCount(); }

int MapController::selectionRectCount() const { return static_cast<int>(map_view_state_.selection().rectCount()); }

int MapController::modifiedChunkCount() const {
    if (!loader_) return 0;
    return loader_->chunkModifyCounts().second;
}

int MapController::deletedChunkCount() const {
    if (!loader_) return 0;
    return loader_->chunkModifyCounts().first;
}

bool MapController::deleteOutsideAvailable() const { return loader_ && loader_->preloadAllChunkCoords() && loader_->chunkCoordsReady(); }

bool MapController::selectionDragging() const { return map_view_state_.selection().isDragging(); }

QVector<QRect> MapController::selectionRects() const {
    QVector<QRect> result;
    for (const auto& rect : map_view_state_.selection().region()) result.append(rect);
    return result;
}

QRect MapController::rectangularSelection() const {
    const auto& region = map_view_state_.selection().region();
    return region.rectCount() == 1 ? region.boundingRect() : QRect{};
}

QRect MapController::selectionDragRect() const {
    return map_view_state_.selection().isDragging() ? map_view_state_.selection().dragRect() : QRect();
}

bool MapController::selectionContainsChunkAt(const QPointF& view_position) const {
    if (map_view_state_.selection().isEmpty()) return false;
    const auto chunk = map_view_state_.chunkPosAt(view_position, map_view_state_.viewportSize());
    return map_view_state_.selection().region().contains(QPoint(chunk.x, chunk.z));
}

QVariantMap MapController::blockCoordinatesAt(const QPointF& view_position) const { return blockAt(view_position, false); }

QVariantMap MapController::blockInfoAt(const QPointF& view_position) const { return blockAt(view_position, true); }

QVariantMap MapController::blockAt(const QPointF& view_position, bool includeDetails) const {
    QVariantMap result;
    const QPoint block = map_view_state_.blockPosAt(view_position, map_view_state_.viewportSize());
    const int dimension = map_view_state_.dim();
    const auto chunk_x = static_cast<int>(std::floor(block.x() / 16.0));
    const auto chunk_z = static_cast<int>(std::floor(block.y() / 16.0));
    result.insert(QStringLiteral("blockX"), block.x());
    result.insert(QStringLiteral("blockZ"), block.y());
    result.insert(QStringLiteral("chunkX"), chunk_x);
    result.insert(QStringLiteral("chunkZ"), chunk_z);
    result.insert(QStringLiteral("dimension"), dimension);
    if (!loader_ || !loader_->isOpen()) return result;

    const bl::block_pos pos(block.x(), 0, block.y());
    const auto tips = loader_->getBlockTips(pos, dimension);
    if (tips.height > -128) result.insert(QStringLiteral("blockY"), tips.height);
    if (!includeDetails) return result;

    const std::string block_name = loader_->getBlockName(pos, dimension);
    result.insert(QStringLiteral("blockName"), QString::fromStdString(block_name));
    result.insert(QStringLiteral("biomeName"), QString::fromStdString(bl::get_biome_name(tips.biome)));
    result.insert(QStringLiteral("biomeId"), static_cast<int>(tips.biome));
    result.insert(QStringLiteral("altitude"), tips.height);
    result.insert(QStringLiteral("tpCommand"), QStringLiteral("tp @s %1 ~ %2").arg(block.x()).arg(block.y()));
    return result;
}

QVariantMap MapController::voxelViewArea() const {
    QVariantMap result;
    QRect area = map_view_state_.selection().region().boundingRect();
    if (area.isEmpty()) {
        const auto [min_chunk, max_chunk, unused] = map_view_state_.renderRange();
        Q_UNUSED(unused);
        area = QRect(QPoint(min_chunk.x, min_chunk.z), QPoint(max_chunk.x, max_chunk.z));
    }
    if (area.isEmpty()) return result;

    const ChunkArea chunks{area.left(), area.top(), area.right(), area.bottom(), map_view_state_.dim()};
    if (!chunks.valid()) return result;
    result.insert(QStringLiteral("minX"), chunks.minChunkX);
    result.insert(QStringLiteral("minZ"), chunks.minChunkZ);
    result.insert(QStringLiteral("maxX"), chunks.maxChunkX);
    result.insert(QStringLiteral("maxZ"), chunks.maxChunkZ);
    result.insert(QStringLiteral("dimension"), chunks.dimension);
    return result;
}

QVariantList MapController::customDimensionOptions() const {
    QVariantList result;
    if (!loader_ || !loader_->isOpen()) return result;

    // Read the table from the database so dimensions registered during this
    // session show up without reopening the world.
    auto table = dimensionpack::readDimensionTable(loader_->level());
    std::vector<std::pair<std::string, int>> dimensions;
    dimensions.reserve(table.size());
    for (const auto& [name, id] : table) dimensions.emplace_back(name, id);
    if (dimensions.empty()) dimensions = loader_->customDimensions();
    std::sort(dimensions.begin(), dimensions.end(), [](const auto& lhs, const auto& rhs) {
        return QString::localeAwareCompare(QString::fromStdString(lhs.first), QString::fromStdString(rhs.first)) < 0;
    });

    for (const auto& [name, dimension] : dimensions) {
        QVariantMap option;
        option.insert(QStringLiteral("name"), QString::fromStdString(name));
        option.insert(QStringLiteral("id"), dimension);
        result.append(option);
    }
    return result;
}

namespace {
    DimensionBundle makeDimensionBundle(AsyncLevelLoader& loader, int dimension, const QString& displayName, const ExportedRegion& region) {
        DimensionBundle bundle;
        const auto table = dimensionpack::readDimensionTable(loader.level());
        bundle.sourceWorldName = QFileInfo(QString::fromStdString(loader.level().root_path())).fileName();
        bundle.sourceDimensionName = dimension == 0   ? QStringLiteral("Overworld")
                                     : dimension == 1 ? QStringLiteral("Nether")
                                     : dimension == 2 ? QStringLiteral("The End")
                                                      : QStringLiteral("Dimension %1").arg(dimension);
        for (const auto& [name, id] : table) {
            if (id == dimension) {
                bundle.sourceDimensionName = QString::fromStdString(name);
                break;
            }
        }
        bundle.sourceDimensionId = dimension;
        bundle.displayName = displayName.trimmed().isEmpty() ? bundle.sourceDimensionName : displayName.trimmed();
        int min_x = INT32_MAX;
        int min_z = INT32_MAX;
        int max_x = INT32_MIN;
        int max_z = INT32_MIN;
        for (const auto& chunk : region.chunks()) {
            const auto pos = chunk.pos();
            min_x = std::min(min_x, pos.x);
            min_z = std::min(min_z, pos.z);
            max_x = std::max(max_x, pos.x);
            max_z = std::max(max_z, pos.z);
        }
        bundle.minChunkX = min_x;
        bundle.minChunkZ = min_z;
        bundle.maxChunkX = max_x;
        bundle.maxChunkZ = max_z;
        return bundle;
    }
}  // namespace

QVariantMap MapController::clipboardDimensionInfo() const {
    const QByteArray data = context_.binaryClipboard().read(BinaryClipboard::PayloadKind::DimensionBundle);
    const auto bundle = DimensionBundle::deserialize(data);
    QVariantMap info;
    if (!bundle) return info;
    info.insert(QStringLiteral("sourceWorldName"), bundle->sourceWorldName);
    info.insert(QStringLiteral("sourceDimensionName"), bundle->sourceDimensionName);
    info.insert(QStringLiteral("sourceDimensionId"), bundle->sourceDimensionId);
    info.insert(QStringLiteral("displayName"), bundle->displayName);
    info.insert(QStringLiteral("minChunkX"), bundle->minChunkX);
    info.insert(QStringLiteral("minChunkZ"), bundle->minChunkZ);
    info.insert(QStringLiteral("maxChunkX"), bundle->maxChunkX);
    info.insert(QStringLiteral("maxChunkZ"), bundle->maxChunkZ);
    return info;
}

bool MapController::copyDimensionAsync(int dimension, const QString& displayName) {
    if (!loader_ || !loader_->isOpen() || operationRunning() || editing_blocked_) return false;
    return startRegionOperation(
        tr("Copying dimension…"),
        [displayName](AsyncLevelLoader& loader, const QRegion&, int dim) {
            ExportedRegion region;
            for (const auto& cp : loader.chunkCoords().chunksInDimension(dim)) {
                if (auto raw = loader.getRawChunk(cp)) region.addChunk(*raw);
            }
            if (region.isEmpty()) return SelectionOperationResult::status(false, tr("This dimension has no chunks to copy."));
            const auto bytes = region.serialize();
            DimensionBundle bundle = makeDimensionBundle(loader, dim, displayName, region);
            bundle.payload = QByteArray(bytes.data(), static_cast<qsizetype>(bytes.size()));
            return SelectionOperationResult::withClipboard(bundle.serialize(), BinaryClipboard::PayloadKind::DimensionBundle);
        },
        QRegion(0, 0, 1, 1), dimension, QStringLiteral("copy-dimension"));
}

bool MapController::exportDimensionAsync(int dimension, const QString& displayName, const QUrl& destination) {
    if (!loader_ || !loader_->isOpen() || operationRunning() || editing_blocked_ || destination.isEmpty()) return false;
    QUrl target = destination;
    if (target.isLocalFile()) {
        QString path = target.toLocalFile();
        if (QFileInfo(path).suffix().compare(QStringLiteral("bdim"), Qt::CaseInsensitive) != 0) path += QStringLiteral(".bdim");
        target = QUrl::fromLocalFile(path);
    }
    return startRegionOperation(
        tr("Exporting dimension…"),
        [displayName, target](AsyncLevelLoader& loader, const QRegion&, int dim) {
            ExportedRegion region;
            for (const auto& cp : loader.chunkCoords().chunksInDimension(dim)) {
                if (auto raw = loader.getRawChunk(cp)) region.addChunk(*raw);
            }
            if (region.isEmpty()) return SelectionOperationResult::status(false, tr("This dimension has no chunks to export."));
            const auto bytes = region.serialize();
            DimensionBundle bundle = makeDimensionBundle(loader, dim, displayName, region);
            bundle.payload = QByteArray(bytes.data(), static_cast<qsizetype>(bytes.size()));
            const QString error = io::DocumentIo::writeBytes(target, bundle.serialize());
            return SelectionOperationResult::status(error.isEmpty(),
                                                    error.isEmpty() ? QString() : tr("Could not write the dimension file: %1").arg(error));
        },
        QRegion(0, 0, 1, 1), dimension, QStringLiteral("export-dimension"));
}

bool MapController::addDimensionFromClipboardAsync(const QString& displayName, const QString& identifier, int offsetX, int offsetZ) {
    const QByteArray data = context_.binaryClipboard().read(BinaryClipboard::PayloadKind::DimensionBundle);
    if (data.isEmpty()) {
        emit operationFailed(tr("The clipboard does not contain a copied dimension."));
        return false;
    }
    return startDimensionImport(data, displayName, identifier, offsetX, offsetZ);
}

bool MapController::addDimensionFromFileAsync(const QUrl& source, const QString& displayName, const QString& identifier, int offsetX,
                                              int offsetZ) {
    if (source.isEmpty()) return false;
    const auto read = io::fileSystem().readAll(source);
    if (!read.ok()) {
        emit operationFailed(tr("Could not read the dimension file: %1").arg(read.error));
        return false;
    }
    return startDimensionImport(read.data, displayName, identifier, offsetX, offsetZ);
}

bool MapController::startDimensionImport(const QByteArray& data, const QString& displayName, const QString& identifier, int offsetX,
                                         int offsetZ) {
    if (!loader_ || !loader_->isOpen() || operationRunning() || editing_blocked_) return false;
    return startRegionOperation(
        tr("Importing third-party dimension…"),
        [data, displayName, identifier, offsetX, offsetZ](AsyncLevelLoader& loader, const QRegion&, int) {
            std::optional<DimensionBundle> bundle = DimensionBundle::deserialize(data);
            if (!bundle) {
                // Also accept plain .bchks region exports from the selection system.
                const ExportedRegion legacy = ExportedRegion::deserialize(data.constData(), static_cast<size_t>(data.size()));
                if (legacy.isEmpty())
                    return SelectionOperationResult::status(false, tr("The clipboard does not contain a valid dimension bundle."));
                DimensionBundle wrapped;
                wrapped.displayName = displayName.trimmed();
                int min_x = INT32_MAX, min_z = INT32_MAX, max_x = INT32_MIN, max_z = INT32_MIN;
                for (const auto& chunk : legacy.chunks()) {
                    const auto pos = chunk.pos();
                    min_x = std::min(min_x, pos.x);
                    min_z = std::min(min_z, pos.z);
                    max_x = std::max(max_x, pos.x);
                    max_z = std::max(max_z, pos.z);
                }
                wrapped.minChunkX = min_x;
                wrapped.minChunkZ = min_z;
                wrapped.maxChunkX = max_x;
                wrapped.maxChunkZ = max_z;
                wrapped.payload = data;
                bundle = std::move(wrapped);
            }
            ExportedRegion region = ExportedRegion::deserialize(bundle->payload.constData(), static_cast<size_t>(bundle->payload.size()));
            if (region.isEmpty()) return SelectionOperationResult::status(false, tr("The dimension bundle contains no chunks."));

            auto table = dimensionpack::readDimensionTable(loader.level());
            const QString ident =
                identifier.trimmed().isEmpty()
                    ? dimensionpack::makeIdentifier(displayName.trimmed().isEmpty() ? bundle->displayName : displayName.trimmed(), table)
                    : identifier.trimmed();
            if (table.count(ident.toStdString()) > 0)
                return SelectionOperationResult::status(false, tr("Dimension %1 already exists in this world.").arg(ident));
            const int target_dim = dimensionpack::allocateDimensionId(table);
            if (target_dim <= 0) return SelectionOperationResult::status(false, tr("No free dimension ID is available."));

            const QString pack_error = dimensionpack::writeDeclaration(QString::fromStdString(loader.level().root_path()), ident);
            if (!pack_error.isEmpty())
                return SelectionOperationResult::status(false, tr("Could not install the dimension declaration: %1").arg(pack_error));

            for (auto& chunk : region.chunks()) {
                const auto pos = chunk.pos();
                chunk.move_to(bl::chunk_pos(pos.x + offsetX, pos.z + offsetZ, target_dim), &loader.level());
            }
            const auto edit = loader.putRawChunks(region.chunks());
            if (!edit) return SelectionOperationResult::status(false, tr("Some imported chunks could not be staged."));

            table[ident.toStdString()] = target_dim;
            std::unordered_map<std::string, std::string> global_modifies;
            global_modifies[bl::bedrock_level::CUSTOM_DIM_TABLE_KEY] = dimensionpack::encodeDimensionTable(table);
            const auto commit = loader.commitEdits(global_modifies, nullptr);
            if (!commit.success) return SelectionOperationResult::status(false, commit.error);

            auto result = SelectionOperationResult::status(true);
            result.registeredIdentifier = ident;
            result.registeredDimensionId = target_dim;
            result.registeredBlockX = (bundle->minChunkX + bundle->maxChunkX + 1) * 8 + offsetX * 16;
            result.registeredBlockZ = (bundle->minChunkZ + bundle->maxChunkZ + 1) * 8 + offsetZ * 16;
            return result;
        },
        QRegion(0, 0, 1, 1), dimension(), QStringLiteral("import-dimension"));
}

bool MapController::exportDimensionPackAsync(const QUrl& destination) {
    if (!loader_ || !loader_->isOpen() || destination.isEmpty()) return false;
    const QString error = dimensionpack::exportMcpack(QString::fromStdString(loader_->level().root_path()), destination);
    if (!error.isEmpty()) {
        emit operationFailed(tr("Could not export the behavior pack: %1").arg(error));
        return false;
    }
    return true;
}

QString MapController::teleportCommand(const QString& identifier, int blockX, int blockY, int blockZ) const {
    return QStringLiteral("/execute in %1 run tp @s %2 %3 %4").arg(identifier).arg(blockX).arg(blockY).arg(blockZ);
}

void MapController::setLevelLoader(AsyncLevelLoader* loader) {
    if (loader_ == loader) return;
    region_import_.cancel();
    if (loader_) disconnect(loader_, nullptr, this, nullptr);
    loader_ = loader;
    initial_position_applied_ = false;
    if (loader_) {
        centerOnInitialMapPosition();
        auto filter = loader_->filter();
        filter.cave_mode_ = layer() == MapRenderOptions::Cave;
        loader_->setFilter(filter);
        connect(loader_, &AsyncLevelLoader::chunkCoordsPreloadFinished, this, [this] {
            emit deleteOutsideAvailableChanged();
            emit worldStateChanged();
        });
        connect(loader_, &AsyncLevelLoader::terrainInvalidated, this, &MapController::mapDataChanged);
        // Cached GPU tiles can outlive their CPU region, so rebaking heights may not deliver a new tile.
        connect(loader_, &AsyncLevelLoader::regionBaked, this, [this](const RegionRenderResult& result) {
            if (!obliqueView() && result.pos.dim == dimension() && result.region && result.region->valid)
                emit blockHeightsReady(QRect(result.pos.x, result.pos.z, constant::RW, constant::RW));
        });
        connect(loader_, &AsyncLevelLoader::dirtyChanged, this, &MapController::modificationStateChanged);
    }
    emit modificationStateChanged();
    emit deleteOutsideAvailableChanged();
    emit transparentVoidChanged();
    emit worldStateChanged();
}

void MapController::setTerrainLayerBudget(int layers) {
    if (terrain_layer_budget_ == layers) return;
    terrain_layer_budget_ = layers;
    applyZoomLimits();
}

void MapController::applyZoomLimits() {
    const bool overview = layer() != MapRenderOptions::Cave && loader_ && loader_->chunkOverviewEnabled() &&
                          settings().preloadAllChunkCoords && settings().chunkOverviewEnabled;
    map_view_state_.applyTerrainZoomLimits(overview, terrain_layer_budget_);
}

void MapController::setViewportSize(const QSize& size) {
    map_view_state_.setViewportSize(size);
    applyZoomLimits();
    centerOnInitialMapPosition();
}

void MapController::setDimension(int dimension) {
    if (dimension != this->dimension()) {
        if (operationRunning()) return;
        cancelSelectionDrag();
        region_import_.cancel();
    }
    map_view_state_.setDim(dimension);
}

void MapController::transformGesture(qreal factor, const QPointF& previous, const QPointF& position) {
    if (!std::isfinite(factor) || factor <= 0.0 || !std::isfinite(previous.x()) || !std::isfinite(previous.y()) ||
        !std::isfinite(position.x()) || !std::isfinite(position.y()))
        return;
    applyZoomLimits();
    const qreal scale = map_view_state_.scale();
    if (!std::isfinite(scale) || scale <= 0.0) return;
    // Move the old centroid onto the new one before zooming around it. Publish
    // only the combined transform so the renderer cannot observe half a pinch.
    map_view_state_.translate(map_view_state_.mapDragDelta(position - previous) / scale, false);
    map_view_state_.zoomBy(factor, position);
}

void MapController::zoomAdjacent(int direction, const QPointF& anchor) {
    applyZoomLimits();
    map_view_state_.zoomToAdjacentLevel(direction, anchor);
}

void MapController::pan(qreal dx, qreal dy) {
    const qreal scale = std::abs(map_view_state_.scale());
    if (scale > 0.0) {
        map_view_state_.translate(map_view_state_.mapDragDelta(QPointF(dx, dy)) / scale, false);
        emit cameraMoved();
    }
}

void MapController::gotoBlock(int x, int z) { (void)centerOnBlockPosition(x, z); }

void MapController::centerOnInitialMapPosition() {
    if (initial_position_applied_ || !loader_ || !loader_->isOpen() || map_view_state_.viewportSize().isEmpty()) return;

    QPointF position{0.0, 0.0};
    const QString mode = settings().initialMapPosition;
    if (mode == QStringLiteral("world_spawn")) {
        if (const auto spawn = loader_->worldSpawnPosition()) position = QPointF(spawn->x, spawn->z);
    } else if (mode == QStringLiteral("player")) {
        if (const auto player = loader_->localPlayerPosition()) position = QPointF(player->x, player->z);
    }

    initial_position_applied_ = centerOnBlockPosition(position.x(), position.y());
}

bool MapController::centerOnBlockPosition(qreal x, qreal z) {
    const qreal scale = std::abs(map_view_state_.scaleLevel());
    const QSize size = map_view_state_.viewportSize();
    if (size.isEmpty() || !std::isfinite(scale) || scale <= 0.0) return false;

    map_view_state_.translate(map_view_state_.centerWorldPos() - QPointF(x / 16.0, z / 16.0));
    return true;
}

void MapController::setLayer(int layer) {
    if (layer < MapRenderOptions::Terrain || layer > MapRenderOptions::Cave) return;
    const auto next_layer = static_cast<MapRenderOptions::LayerType>(layer);
    if (map_view_state_.options().layer == next_layer) return;

    if (loader_) {
        auto filter = loader_->filter();
        filter.cave_mode_ = next_layer == MapRenderOptions::Cave;
        loader_->setFilter(filter);
    }
    map_view_state_.setLayer(next_layer);
    applyZoomLimits();
    if (loader_) {
        loader_->reloadFilteredRegions();
        emit mapFilterChanged();
    }
}

QVariantMap MapController::overlays() const {
    QVariantMap result;
    for (const auto type : magic_enum::enum_values<MapRenderOptions::OtherType>()) {
        const auto name = magic_enum::enum_name(type);
        QVariantMap state;
        state.insert(QStringLiteral("type"), static_cast<int>(type));
        state.insert(QStringLiteral("enabled"), map_view_state_.options().getOther(type));
        result.insert(QString::fromLatin1(name.data(), static_cast<qsizetype>(name.size())), state);
    }
    return result;
}

void MapController::setOverlay(int type, bool enabled) {
    const auto overlay = magic_enum::enum_cast<MapRenderOptions::OtherType>(type);
    if (!overlay || map_view_state_.options().getOther(*overlay) == enabled) return;
    map_view_state_.setOther(*overlay, enabled);
    emit overlaysChanged();
}

void MapController::toggleOverlay(int type) {
    const auto overlay = magic_enum::enum_cast<MapRenderOptions::OtherType>(type);
    if (!overlay) return;
    map_view_state_.setOther(*overlay, !map_view_state_.options().getOther(*overlay));
    emit overlaysChanged();
}

void MapController::setSelectionMode(int mode) {
    map_view_state_.setSelectionMode(static_cast<ChunkSelection::Mode>(mode));
    emit selectionModeChanged();
}

void MapController::clearSelection() { map_view_state_.clearSelection(); }

void MapController::beginSelectionDragAt(const QPointF& view_position) {
    if (obliqueView() || region_import_.active() || region_import_.loading() || operationRunning()) return;
    map_view_state_.beginSelectionDrag(map_view_state_.chunkPosAt(view_position, map_view_state_.viewportSize()));
}

void MapController::updateSelectionDragAt(const QPointF& view_position) {
    if (!map_view_state_.selection().isDragging()) return;
    map_view_state_.updateSelectionDrag(map_view_state_.chunkPosAt(view_position, map_view_state_.viewportSize()));
}

void MapController::finishSelectionDrag() {
    if (map_view_state_.selection().isDragging()) map_view_state_.finishSelectionDrag();
}

void MapController::cancelSelectionDrag() {
    if (map_view_state_.selection().isDragging()) map_view_state_.cancelSelectionDrag();
}

MapController::SelectionOperationResult MapController::SelectionOperationResult::fromEdit(const ChunkEditResult& edit, QString error) {
    SelectionOperationResult result;
    result.success = static_cast<bool>(edit);
    result.error = std::move(error);
    result.affectedRegions = edit.affectedRegions.size();
    return result;
}

bool MapController::deleteSelectionAsync() {
    return startSelectionOperation(
        tr("Deleting selected chunks…"),
        [](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            const auto edit = ChunkOperator::deleteRegion(region, loader, dimension);
            const auto error = edit ? QString() : MapController::tr("Some selected chunks could not be deleted.");
            return SelectionOperationResult::fromEdit(edit, error);
        },
        QStringLiteral("delete-selection"));
}

bool MapController::deleteOutsideSelectionAsync() {
    if (!deleteOutsideAvailable()) return false;
    return startSelectionOperation(
        tr("Deleting chunks outside the selection…"),
        [](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            const auto edit = ChunkOperator::deleteOutsideRegion(region, loader, dimension);
            const auto error = edit ? QString() : MapController::tr("Some chunks outside the selection could not be deleted.");
            return SelectionOperationResult::fromEdit(edit, error);
        },
        QStringLiteral("delete-outside-selection"));
}

bool MapController::createVoidSelectionAsync() {
    return startSelectionOperation(
        tr("Clearing selected chunks…"),
        [](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            const auto edit = ChunkOperator::createVoid(region, loader, dimension);
            const auto error = edit ? QString() : MapController::tr("Some selected chunks could not be cleared.");
            return SelectionOperationResult::fromEdit(edit, error);
        },
        QStringLiteral("create-void"));
}

bool MapController::setSelectionBiomeAsync(int biome) {
    if (!magic_enum::enum_contains<bl::biome>(biome) || biome == static_cast<int>(bl::biome::none)) return false;
    const auto selected_biome = static_cast<bl::biome>(biome);
    const auto biome_name = magic_enum::enum_name(selected_biome);
    return startSelectionOperation(
        tr("Applying biome…"),
        [selected_biome](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            const auto edit = ChunkOperator::setRegionBiome(region, loader, selected_biome, dimension);
            const auto error =
                edit ? QString()
                     : MapController::tr("Biome applied to %1 chunks. Failed to update %2 chunks.").arg(edit.changed).arg(edit.failed);
            return SelectionOperationResult::fromEdit(edit, error);
        },
        QStringLiteral("set-selection-biome/%1/%2")
            .arg(biome)
            .arg(QString::fromLatin1(biome_name.data(), static_cast<qsizetype>(biome_name.size()))));
}

bool MapController::copySelectionAsync() {
    if (!QGuiApplication::clipboard()) {
        emit operationFailed(tr("The clipboard is not available."));
        return false;
    }
    return startSelectionOperation(
        tr("Copying selected chunks…"),
        [](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            ExportedRegion exported;
            for (const auto& rect : region) {
                for (int x = rect.x(); x < rect.x() + rect.width(); ++x) {
                    for (int z = rect.y(); z < rect.y() + rect.height(); ++z) {
                        const auto raw = loader.getRawChunk(bl::chunk_pos(x, z, dimension));
                        if (raw) exported.addChunk(*raw);
                    }
                }
            }
            if (exported.isEmpty())
                return SelectionOperationResult::status(false, MapController::tr("No chunks were found in the selection."));
            const auto bytes = exported.serialize();
            return SelectionOperationResult::withClipboard(QByteArray(bytes.data(), static_cast<qsizetype>(bytes.size())));
        },
        QStringLiteral("copy-selection"));
}

bool MapController::exportSelectionAsync(const QUrl& destination) {
    if (destination.isEmpty()) return false;
    QUrl target = destination;
    if (target.isLocalFile()) {
        QString path = target.toLocalFile();
        if (QFileInfo(path).suffix().compare(QStringLiteral("bchks"), Qt::CaseInsensitive) != 0) path += QStringLiteral(".bchks");
        target = QUrl::fromLocalFile(path);
    }
    LOG_F(INFO, "Map region export requested: output=%s", target.toString(QUrl::FullyEncoded).toStdString().c_str());
    return startSelectionOperation(
        tr("Exporting selected chunks…"),
        [target](AsyncLevelLoader& loader, const QRegion& region, int dimension) {
            const bool success = ChunkOperator::exportRegion(region, target, loader, dimension);
            return SelectionOperationResult::status(success,
                                                    success ? QString() : QStringLiteral("The selected chunks could not be exported."));
        },
        QStringLiteral("export-selection"));
}

bool MapController::beginImportAsync(const QUrl& source, int chunkX, int chunkZ) {
    if (!loader_ || !loader_->isOpen() || operationRunning() || editing_blocked_) return false;
    LOG_F(INFO, "Map region import requested: source=%s, anchor=(%d, %d), dimension=%d",
          source.toString(QUrl::FullyEncoded).toStdString().c_str(), chunkX, chunkZ, dimension());
    cancelSelectionDrag();
    return region_import_.loadFile(source, QPoint(chunkX, chunkZ), dimension());
}

bool MapController::beginPasteAsync(int chunkX, int chunkZ) {
    if (!loader_ || !loader_->isOpen() || operationRunning() || editing_blocked_ || region_import_.active() || region_import_.loading())
        return false;
    // Capture the payload on the GUI thread. The worker owns this snapshot, so
    // later clipboard changes cannot affect an in-progress placement.
    QByteArray bytes = context_.binaryClipboard().read(BinaryClipboard::PayloadKind::ChunkRegion);
    if (bytes.isEmpty()) {
        emit operationFailed(tr("The clipboard does not contain any copied chunks."));
        return false;
    }
    LOG_F(INFO, "Map region paste requested: anchor=(%d, %d), dimension=%d, payloadBytes=%lld", chunkX, chunkZ, dimension(),
          static_cast<long long>(bytes.size()));
    cancelSelectionDrag();
    return region_import_.loadBytes(std::move(bytes), tr("Clipboard"), QPoint(chunkX, chunkZ), dimension());
}

bool MapController::beginImportDragAt(const QPointF& position) {
    if (operationRunning() || editing_blocked_) return false;
    return region_import_.beginDrag(map_view_state_.transformForViewport(map_view_state_.viewportSize()).inverted().map(position));
}

void MapController::updateImportDragAt(const QPointF& position) {
    if (operationRunning() || editing_blocked_) return;
    region_import_.updateDrag(map_view_state_.transformForViewport(map_view_state_.viewportSize()).inverted().map(position));
}

void MapController::endImportDrag() { region_import_.endDrag(); }

void MapController::cancelImport() {
    if (!operationRunning()) region_import_.cancel();
}

bool MapController::confirmImport() {
    if (!region_import_.active() || region_import_.loading() || region_import_.dimension() != dimension()) return false;
    region_import_.endDrag();
    const auto source = region_import_.source();
    const QPoint offset = region_import_.offset();
    const QRect import_bounds = region_import_.region().boundingRect();
    LOG_F(INFO, "Map imported region commit requested: sourceChunks=%d, offset=(%d, %d), bounds=(%d, %d)-(%d, %d), dimension=%d",
          region_import_.chunkCount(), offset.x(), offset.y(), import_bounds.left(), import_bounds.top(), import_bounds.right(),
          import_bounds.bottom(), region_import_.dimension());
    return startRegionOperation(
        tr("Importing chunks…"),
        [source, offset](AsyncLevelLoader& loader, const QRegion&, int dimension) {
            try {
                const auto edit = ChunkOperator::importRegion(*source, loader, offset, dimension);
                auto result = SelectionOperationResult::fromEdit(
                    edit, edit ? QString() : MapController::tr("Some imported chunks could not be written."));
                result.imported = true;
                return result;
            } catch (const std::exception& error) {
                return SelectionOperationResult::status(
                    false, MapController::tr("The region could not be imported: %1").arg(QString::fromUtf8(error.what())));
            } catch (...) {
                return SelectionOperationResult::status(false, MapController::tr("The region could not be imported."));
            }
        },
        region_import_.region(), region_import_.dimension(), QStringLiteral("import-region"));
}

QVariantList MapController::biomeOptions() const {
    QVariantList result;
    magic_enum::enum_for_each<bl::biome>([&](auto value) {
        constexpr auto entry = value;
        if constexpr (entry != bl::biome::none) {
            QVariantMap item;
            item.insert(QStringLiteral("value"), static_cast<int>(entry));
            item.insert(QStringLiteral("name"), QString::fromStdString(bl::get_biome_name(entry)));
            const auto color = bl::get_biome_color(entry);
            item.insert(QStringLiteral("color"), QColor(color.r, color.g, color.b, color.a));
            result.append(item);
        }
    });
    return result;
}

QVariantMap MapController::mapFilterOptions() const {
    return loader_ ? filter_options::toMap(loader_->filter()) : filter_options::toMap(MapFilter{});
}

bool MapController::applyMapFilterOptions(const QVariantMap& options) {
    if (!loader_ || !loader_->isOpen()) return false;

    auto filter = filter_options::fromMap(options);
    filter.cave_mode_ = layer() == MapRenderOptions::Cave;

    loader_->setFilter(filter);
    loader_->reloadFilteredRegions();
    emit mapFilterChanged();
    return true;
}

bool MapController::startSelectionOperation(QString text, SelectionOperation operation, QString action) {
    if (map_view_state_.selection().isEmpty() || region_import_.active() || region_import_.loading()) return false;

    const QRegion region = map_view_state_.selection().region();
    const int dimension = map_view_state_.dim();
    return startRegionOperation(std::move(text), std::move(operation), region, dimension, std::move(action));
}

bool MapController::startRegionOperation(QString text, SelectionOperation operation, const QRegion& region, int dimension, QString action) {
    if (!operation || operationRunning() || editing_blocked_ || !loader_ || !loader_->isOpen() || region.isEmpty()) return false;
    operation_region_ = region;
    operation_dimension_ = dimension;
    operation_name_ = std::move(action);
    operation_text_ = std::move(text);
    emit operationChanged();
    const auto [deleted_chunks, modified_chunks] = loader_->chunkModifyCounts();
    logMapOperation(loguru::Verbosity_INFO, "started", operation_name_, dimension, region, deleted_chunks, modified_chunks);
    operation_watcher_.setFuture(QtConcurrent::run([loader = loader_, region, dimension, operation = std::move(operation)]() mutable {
        try {
            return operation(*loader, region, dimension);
        } catch (const std::exception& error) {
            return SelectionOperationResult::status(false, QString::fromUtf8(error.what()));
        } catch (...) {
            return SelectionOperationResult::status(false, QStringLiteral("The map operation failed."));
        }
    }));
    return true;
}

void MapController::finishSelectionOperation() {
    const auto result = operation_watcher_.result();

    const QRegion completed_region = operation_region_;
    const QString completed_action = operation_name_;
    operation_region_ = {};
    operation_name_.clear();
    operation_text_.clear();
    const auto progress = std::exchange(export_progress_, {});
    emit operationChanged();
    if (progress && progress->canceled) return;
    if (!result.success) {
        emit operationFailed(result.error.isEmpty() ? QStringLiteral("The map operation failed.") : result.error);
        return;
    }
    if (!result.clipboard.isEmpty()) {
        if (!context_.binaryClipboard().write(result.clipboardKind, result.clipboard)) {
            emit operationFailed(tr("The clipboard is not available."));
            return;
        }
    }
    if (result.imported) {
        region_import_.cancel();
        map_view_state_.setSelectionRegion(completed_region);
    }
    const auto [deleted_chunks, modified_chunks] = loader_ ? loader_->chunkModifyCounts() : std::pair<int, int>{};
    const MapOperationLogResult log_result{result.affectedRegions, result.clipboard.size()};
    logMapOperation(loguru::Verbosity_INFO, "finished", completed_action, operation_dimension_, completed_region, deleted_chunks,
                    modified_chunks, &log_result);
    if (!result.registeredIdentifier.isEmpty()) {
        emit dimensionRegistered(result.registeredIdentifier, result.registeredDimensionId,
                                 teleportCommand(result.registeredIdentifier, result.registeredBlockX, 80, result.registeredBlockZ));
    }
    emit operationFinished();
}

QFuture<void> MapController::prepareClose() {
    cancelMapExport();
    setEditingBlocked(true);
    setLevelLoader(nullptr);
    disconnect(&operation_watcher_, nullptr, this, nullptr);
    return QtFuture::whenAll(operation_watcher_.future(), region_import_.pendingLoad());
}

void MapController::waitForOperation() {
    cancelMapExport();
    region_import_.cancel();
    region_import_.waitForLoad();
    if (operation_watcher_.isRunning()) operation_watcher_.waitForFinished();
}

void MapController::copyText(const QString& text) const {
    if (auto* clipboard = QGuiApplication::clipboard()) clipboard->setText(text);
}
