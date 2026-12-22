#pragma once

#include <mln/renderer/sources/render_tile_source.hpp>
#include <mln/style/sources/tile_source_impl.hpp>
#include <mln/util/range.hpp>

#include <functional>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace mln {

class RasterDEMTile;

class RenderRasterDEMSource final : public RenderTileSetSource {
public:
    explicit RenderRasterDEMSource(Immutable<style::TileSource::Impl>, const TaggedScheduler&);

    std::unordered_map<std::string, std::vector<Feature>> queryRenderedFeatures(
        const ScreenLineString& geometry,
        const TransformState& transformState,
        const std::unordered_map<std::string, const RenderLayer*>& layers,
        const RenderedQueryOptions& options,
        const GlobalStateMap* globalState,
        const mat4& projMatrix) const override;

    std::vector<Feature> querySourceFeatures(const SourceQueryOptions&, const GlobalStateMap*) const override;

    uint16_t getTileSize() const override;

    /// Lowest and highest elevation, in meters, of the DEM covering `id`: the tile's own once its
    /// data has loaded, otherwise the deepest loaded ancestor's, which contains it. A range is
    /// kept from the moment the tile's data arrives, also after the tile is dropped or evicted
    /// (see maxElevationRangeEntries), so the answer for an area changes only when DEM data
    /// arrives - not with which tiles the source happens to request or draw. nullopt when no
    /// loaded tile covers `id`.
    std::optional<Range<int32_t>> getElevationRange(const CanonicalTileID& id) const;

    /// Lowest and highest elevation, in meters, of the loaded DEM nearest `id`, for a tile that
    /// no loaded tile covers: that of the loaded tiles inside `id` if there are any, otherwise of
    /// those inside its deepest ancestor that has any, so the whole of the loaded DEM only when
    /// nothing nearer has loaded. It contains the range of every loaded tile inside `id`, and
    /// like getElevationRange it changes only when DEM data arrives. nullopt until a tile has
    /// loaded, and nullopt (flat, at sea level) for a tile with no loaded DEM inside it that
    /// lies in or holds a DEM tile that answered without data: the terrain draws that ground
    /// flat at sea level, and it is no taller than that until its DEM arrives.
    std::optional<Range<int32_t>> getNearbyElevationRange(const CanonicalTileID& id) const;

    /// Calls `fn` with every tile the source holds whose DEM data has loaded: in use this frame or
    /// kept in its cache. Unlike the render tiles, which the tile cover picks from the camera, the
    /// set does not change when the camera moves, only when DEM data arrives or a tile is evicted.
    void forEachLoadedTile(const std::function<void(const RasterDEMTile&)>& fn) const;

private:
    // RenderTileSetSource overrides
    void updateInternal(const Tileset&,
                        const std::vector<Immutable<style::LayerProperties>>&,
                        bool needsRendering,
                        bool needsRelayout,
                        const TileParameters&) override;
    const std::optional<Tileset>& getTileset() const override;
    void onTilesetChanged() override;

    const style::TileSource::Impl& impl() const;

    void onTileChanged(Tile&) override;

    void addElevationRange(const CanonicalTileID&, Range<int32_t>);
    /// Forget the ranges of tiles the pyramid no longer holds, in use or in its cache.
    void keepElevationRangesOfHeldTiles();
    /// Note the held tiles that answered without DEM data (failed, or no content).
    void noteTilesWithoutData();
    /// Whether `id` is a tile that answered without data, lies inside one, or holds one.
    bool touchesTileWithoutData(const CanonicalTileID& id) const;

    /// The range of each tile whose data has arrived.
    std::unordered_map<CanonicalTileID, Range<int32_t>> elevationRanges;
    /// For every ancestor of a tile in elevationRanges, down to z0, the range over all of its
    /// descendants in there: what getNearbyElevationRange reads. They only ever widen, until the
    /// next drop below; the z0 entry spans every kept range of a tile below z0.
    std::unordered_map<CanonicalTileID, Range<int32_t>> descendantElevationRanges;
    /// Tiles that answered without DEM data and have not had data since; the terrain draws them
    /// flat at sea level. Like the ranges, an entry changes only when a DEM response arrives,
    /// not with the tiles the cover asks for, so the covers that read it settle.
    std::unordered_set<CanonicalTileID> tilesWithoutData;
    /// Every ancestor of a tile in tilesWithoutData, down to z0.
    std::unordered_set<CanonicalTileID> ancestorsOfTilesWithoutData;
    /// Entries of the two maps together, some 60 bytes each, so about 0.5 MB at most. Past this
    /// many, the ranges of tiles the pyramid no longer holds are dropped, and the descendant
    /// ranges rebuilt from those it does. Far more than one view loads, ancestors included, so a
    /// still camera cannot cause a second drop.
    static constexpr std::size_t maxElevationRangeEntries = 8192;
};

} // namespace mln
