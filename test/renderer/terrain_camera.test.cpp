#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/bound_options.hpp>
#include <mln/map/camera.hpp>
#include <mln/map/map_options.hpp>
#include <mln/math/angles.hpp>
#include <mln/style/style.hpp>
#include <mln/style/terrain.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/image.hpp>
#include <mln/util/projection.hpp>
#include <mln/util/run_loop.hpp>

#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <thread>

using namespace mln;

namespace {

constexpr uint32_t demTileSize = 64;
// Terrain-RGB encodes elevation as -10000 + (R * 65536 + G * 256 + B) * 0.1, so a flat
// 1000 m plateau is RGB(1, 173, 176): 65536 + 44288 + 176 = 110000.
constexpr double plateauMeters = 1000.0;
// One metre in the Mercator units of the camera position, at the fixture's latitude.
const double mercatorMetre = 1.0 / (util::M2PI * util::EARTH_RADIUS_M * std::cos(util::deg2rad(47.2692)));

std::string makeFlatDEMTile() {
    PremultipliedImage image({demTileSize, demTileSize});
    for (uint32_t i = 0; i < demTileSize * demTileSize; ++i) {
        uint8_t* px = image.data.get() + i * 4;
        px[0] = 1;
        px[1] = 173;
        px[2] = 176;
        px[3] = 255;
    }
    return encodePNG(image);
}

const char* terrainStyle = R"STYLE({
  "version": 8,
  "sources": {
    "dem": {
      "type": "raster-dem",
      "tiles": ["http://example.com/{z}-{x}-{y}.png"],
      "encoding": "mapbox",
      "maxzoom": 2,
      "tileSize": 64
    }
  },
  "terrain": {"source": "dem", "exaggeration": 1.0},
  "layers": []
})STYLE";

// Counts the network requests made for each URL; the stub answers them as usual.
class RequestCountingFileSource : public StubFileSource {
public:
    using StubFileSource::StubFileSource;

    std::unique_ptr<AsyncRequest> request(const Resource& resource, Callback callback) override {
        if (resource.loadingMethod == Resource::LoadingMethod::NetworkOnly) {
            ++networkRequests[resource.url];
        }
        return StubFileSource::request(resource, std::move(callback));
    }

    std::map<std::string, int> networkRequests;
};

struct TerrainCameraTest {
    util::RunLoop loop;
    std::shared_ptr<RequestCountingFileSource> fileSource = std::make_shared<RequestCountingFileSource>(
        ResourceOptions::Default(), ClientOptions());
    std::string tile = makeFlatDEMTile();
    HeadlessFrontend frontend{{256, 256}, 1};
    MapAdapter map;

    // Continuous runs camera transitions on the clock, for tests that do not render.
    explicit TerrainCameraTest(MapMode mode = MapMode::Static, MapObserver& observer = MapObserver::nullObserver())
        : map(frontend, observer, fileSource, MapOptions().withMapMode(mode).withSize(frontend.getSize())) {
        fileSource->tileResponse = [this](const Resource&) {
            Response res;
            res.data = std::make_shared<std::string>(tile);
            return res;
        };
        map.getStyle().loadJSON(terrainStyle);
        map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(2.0).withPitch(60.0));
    }

    double renderAndGetAltitude(int frames) {
        double altitude = 0.0;
        for (int i = 0; i < frames; ++i) {
            loop.runOnce();
            frontend.render(map);
            altitude = map.getCameraOptions({}).centerAltitude.value_or(0.0);
        }
        return altitude;
    }

    // One frame: in Continuous mode without waiting for the map to finish loading, which a map
    // whose DEM keeps failing never does.
    void renderFrame() {
        loop.runOnce();
        if (map.getMapOptions().mapMode() == MapMode::Continuous) {
            frontend.renderOnce(map);
        } else {
            frontend.render(map);
        }
    }

    vec3 eye() const { return *map.getFreeCameraOptions().position; }

    // The camera is where it was, to within a metre.
    void expectEyeAt(const vec3& expected) const {
        const vec3 actual = eye();
        for (int i = 0; i < 3; ++i) {
            EXPECT_NEAR(actual[i], expected[i], mercatorMetre) << "axis " << i;
        }
    }
};

// A fill layer over a geojson source that covers far more tiles than the terrain mesh has,
// beside the DEM that gives the mesh.
const char* drapedFillStyle = R"STYLE({
  "version": 8,
  "sources": {
    "dem": {
      "type": "raster-dem",
      "tiles": ["http://example.com/{z}-{x}-{y}.png"],
      "encoding": "mapbox",
      "maxzoom": 6,
      "tileSize": 64
    },
    "area": {
      "type": "geojson",
      "data": {
        "type": "Feature",
        "properties": {},
        "geometry": {"type": "Polygon", "coordinates": [[[-60, 10], [80, 10], [80, 75], [-60, 75], [-60, 10]]]}
      }
    }
  },
  "terrain": {"source": "dem", "exaggeration": 1.0},
  "layers": [{"id": "area", "type": "fill", "source": "area", "paint": {"fill-color": "#c33"}}]
})STYLE";

struct DrapeMaskCounts {
    int targets = 0; // drape targets re-rendered
    int drawn = 0;   // masks drawn inside them
    int skipped = 0; // masks left out because the tile does not overlap the target
};

// Renders until the geojson tiles have arrived and drawn into the drape targets, then a few
// frames more, summing the counters the target passes add (RenderingStats accumulate across
// frames).
DrapeMaskCounts drapeMasksOverFrames(int maxFrames) {
    util::RunLoop loop;
    auto fileSource = std::make_shared<StubFileSource>(ResourceOptions::Default(), ClientOptions());
    const std::string tile = makeFlatDEMTile();
    fileSource->tileResponse = [&](const Resource&) {
        Response res;
        res.data = std::make_shared<std::string>(tile);
        return res;
    };
    HeadlessFrontend frontend{{390, 844}, 1};
    MapAdapter map(frontend,
                   MapObserver::nullObserver(),
                   fileSource,
                   MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize()));
    map.getStyle().loadJSON(drapedFillStyle);
    map.setBounds(BoundOptions().withMaxPitch(85.0));
    map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(5.0).withPitch(75.0));

    gfx::RenderingStats before;
    DrapeMaskCounts counts;
    int settling = 0;
    for (int i = 0; i < maxFrames && settling < 4; ++i) {
        loop.runOnce();
        const auto stats = frontend.render(map).stats;
        counts.targets += stats.numDrapeTargetsRendered - before.numDrapeTargetsRendered;
        counts.drawn += stats.numDrapeMasksDrawn - before.numDrapeMasksDrawn;
        counts.skipped += stats.numDrapeMasksSkipped - before.numDrapeMasksSkipped;
        before = stats;
        if (counts.drawn > 0) ++settling;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return counts;
}

} // namespace

// With the clamp on (it is off by default), the centre rides the terrain instead of sea level,
// so pitching over high ground does not leave the camera inside the hillside.
TEST(TerrainCamera, CentreRidesTheTerrainSurface) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(true);
    EXPECT_TRUE(test.map.getCenterClampedToGround());

    const double settled = test.renderAndGetAltitude(8);
    EXPECT_NEAR(settled, plateauMeters, 5.0);
}

// A camera placed by its altitude above sea level over high ground starts inside the ground. The
// tile cover then found every tile above the camera and asked for none, the DEM that would lift the
// camera onto the ground included, so the clamp never learned of the ground and the camera stayed
// under it. The cover falls back to the flat footprint, the DEM stays, and the clamp lifts the camera.
TEST(TerrainCamera, ACameraStartingInsideTheGroundIsLiftedOntoIt) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(true);
    // Opened at sea-level altitude over the 1,000 m plateau, close in: the eye is a few hundred
    // meters up, under the ground.
    test.map.jumpTo(CameraOptions().withZoom(15.0).withPitch(60.0));
    const auto eyeMeters = [&] {
        const double mercatorToMeters = util::M2PI * util::EARTH_RADIUS_M * std::cos(util::deg2rad(47.2692));
        return test.eye()[2] * mercatorToMeters;
    };
    ASSERT_LT(eyeMeters(), plateauMeters) << "the camera starts inside the ground";

    test.renderAndGetAltitude(20);
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0);
    EXPECT_GT(eyeMeters(), plateauMeters) << "the camera is above the ground";
}

// A DEM tile of one flat height. Terrain-RGB: -10000 + (R * 65536 + G * 256 + B) * 0.1, so sea level
// is RGB(1, 134, 160) and the 1,000 m plateau RGB(1, 173, 176).
std::string makeFlatDEMTile(uint8_t r, uint8_t g, uint8_t b) {
    PremultipliedImage image({demTileSize, demTileSize});
    for (uint32_t i = 0; i < demTileSize * demTileSize; ++i) {
        uint8_t* px = image.data.get() + i * 4;
        px[0] = r;
        px[1] = g;
        px[2] = b;
        px[3] = 255;
    }
    return encodePNG(image);
}

// alpha-mobile#534: one far camera jump (zoom 9 to 17/18 in the app) turned the whole map black until
// the camera came back to a coarser zoom. The view before the jump had a lot of DEM loaded and its
// centre on low ground, so the clamp had the centre altitude at that low ground. The jump landed on
// ground that was already loaded (it sits in the same coarse DEM tiles) but was higher than the eye,
// so the elevated tile cover came back empty: no tile requests, nothing drawn, and the camera never
// learned of the ground it was under. Here the world is two z2 DEM tiles, sea level in the west and a
// 1,000 m plateau in the east; the view at zoom 2 is centred on the sea and shows both, and the jump
// lands on the plateau at zoom 17.
TEST(TerrainCamera, AFarJumpOntoLoadedHighGroundIsLiftedOntoIt) {
    TerrainCameraTest test;
    const std::string sea = makeFlatDEMTile(1, 134, 160);
    const std::string plateau = makeFlatDEMTile(1, 173, 176);
    // The plateau is the tile column that holds Innsbruck (z2 x=2, from 0 to 90 degrees east).
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        const bool east = resource.url.find("-2-") != std::string::npos;
        res.data = std::make_shared<std::string>(east ? plateau : sea);
        return res;
    };
    test.map.setCenterClampedToGround(true);
    // Unlike renderAndGetAltitude, a frame never waits for the loop to have work: with the bug there
    // is none, the map asks for nothing, and runOnce would block for good.
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.loop.invoke([] {});
            test.loop.runOnce();
            test.frontend.render(test.map);
        }
    };

    // Zoom 2 from over the sea, wide enough to take in the plateau tile as well.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, -5.0}).withZoom(2.0).withPitch(0.0));
    render(6);
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0) << "the centre rides the sea";

    // The far jump, close in over the plateau.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(17.0).withPitch(0.0));
    render(14);
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0)
        << "the camera is lifted onto the ground it jumped to";
}

// The historical worry about a terrain-anchored centre was that raising it re-samples a new
// elevation and runs away. Raising the centre moves the orbit plane, not the centre's lng/lat,
// so it must settle - and the centre must not drift while it does.
TEST(TerrainCamera, CentreElevationSettlesWithoutDrift) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(true);

    test.renderAndGetAltitude(8);
    const auto afterSettling = test.map.getCameraOptions({});
    const double settledAltitude = *afterSettling.centerAltitude;
    // Guard against settling "stably" at sea level, which would make the rest vacuous.
    ASSERT_NEAR(settledAltitude, plateauMeters, 5.0);

    // Ten more frames with nothing else changing.
    const double later = test.renderAndGetAltitude(10);
    const auto atEnd = test.map.getCameraOptions({});

    EXPECT_NEAR(later, settledAltitude, 0.5);
    EXPECT_NEAR(atEnd.center->latitude(), afterSettling.center->latitude(), 1e-6);
    EXPECT_NEAR(atEnd.center->longitude(), afterSettling.center->longitude(), 1e-6);
    EXPECT_NEAR(*atEnd.zoom, *afterSettling.zoom, 1e-6);
}

// Turning it off leaves the camera where the caller put it.
TEST(TerrainCamera, ClampingCanBeTurnedOff) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    EXPECT_FALSE(test.map.getCenterClampedToGround());

    EXPECT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
}

// An app can put the centre at any altitude without moving the camera, and restore a saved camera
// by setting its altitude before its centre and zoom: the same centre and zoom at another altitude
// are a different camera.
TEST(TerrainCamera, CentreAltitudeIsSetAndRestoredKeepingTheView) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));

    const vec3 before = test.eye();
    const double zoomAtSeaLevel = *test.map.getCameraOptions({}).zoom;

    EXPECT_TRUE(test.map.setCenterAltitudeKeepingView(1500.0));
    const CameraOptions saved = test.map.getCameraOptions({});
    EXPECT_NEAR(*saved.centerAltitude, 1500.0, 0.001);
    EXPECT_GT(*saved.zoom, zoomAtSeaLevel);
    test.expectEyeAt(before);
    // Already there: nothing to move.
    EXPECT_FALSE(test.map.setCenterAltitudeKeepingView(1500.0));

    // Somewhere else, at sea level.
    EXPECT_TRUE(test.map.setCenterAltitudeKeepingView(0.0));
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.0, 11.0}).withZoom(9.0));

    // Restore: the altitude first, then the centre and zoom.
    test.map.setCenterAltitudeKeepingView(*saved.centerAltitude);
    test.map.jumpTo(CameraOptions().withCenter(*saved.center).withZoom(*saved.zoom));
    test.expectEyeAt(before);

    // Back at sea level, the original centre and zoom.
    EXPECT_TRUE(test.map.setCenterAltitudeKeepingView(0.0));
    EXPECT_NEAR(*test.map.getCameraOptions({}).zoom, zoomAtSeaLevel, 1e-3);
    test.expectEyeAt(before);
}

// The same restore while a return to sea level still waits, here for the next render of a still
// map after the terrain went: setting the altitude runs the return first, so the jump that follows
// applies the saved centre and zoom at the saved altitude, not at sea level.
TEST(TerrainCamera, CameraRestoredWhileTheReturnWaitsIsKept) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    EXPECT_TRUE(test.map.setCenterAltitudeKeepingView(1500.0));
    const CameraOptions saved = test.map.getCameraOptions({});
    const vec3 savedEye = test.eye();

    // Somewhere else, anchored on the plateau, and then the terrain goes.
    EXPECT_TRUE(test.map.setCenterAltitudeKeepingView(0.0));
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.0, 11.0}).withZoom(9.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    test.map.anchorCenterOnTerrain();
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 0.5);
    test.map.getStyle().setTerrain(nullptr);

    test.map.setCenterAltitudeKeepingView(*saved.centerAltitude);
    test.map.jumpTo(CameraOptions().withCenter(*saved.center).withZoom(*saved.zoom));
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, *saved.centerAltitude, 0.001);
    test.expectEyeAt(savedEye);
}

// A gesture start anchors the centre on the ground being looked at without moving the camera,
// and removing the terrain brings it back to sea level, again without moving the camera:
// otherwise the flat map keeps orbiting a point up in the air.
TEST(TerrainCamera, AnchoredCentreReturnsToSeaLevelWhenTerrainIsRemoved) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);

    const vec3 before = test.eye();
    const double zoomBefore = *test.map.getCameraOptions({}).zoom;

    test.map.anchorCenterOnTerrain();
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 0.5);
    EXPECT_GT(*test.map.getCameraOptions({}).zoom, zoomBefore);
    test.expectEyeAt(before);

    test.map.getStyle().setTerrain(nullptr);
    EXPECT_NEAR(test.renderAndGetAltitude(1), 0.0, 0.001);
    EXPECT_NEAR(*test.map.getCameraOptions({}).zoom, zoomBefore, 1e-3);
    test.expectEyeAt(before);

    // Without terrain there is nothing to anchor on, whatever height was last reported.
    test.map.anchorCenterOnTerrain();
    EXPECT_NEAR(test.map.getCameraOptions({}).centerAltitude.value_or(0.0), 0.0, 0.001);
}

// Near grazing, the line of sight runs almost along the ground: keeping the view would slide the
// centre off towards the horizon, and close to 90 degrees past a pole. The anchor leaves the
// camera alone there instead.
TEST(TerrainCamera, AnchoringAtAGrazingPitchLeavesTheCameraAlone) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(9.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    test.map.setBounds(BoundOptions().withMaxPitch(89.0));
    test.map.jumpTo(CameraOptions().withPitch(89.0));
    const vec3 before = test.eye();

    test.map.anchorCenterOnTerrain();
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, 0.0, 0.001);
    EXPECT_NEAR(*camera.zoom, 9.0, 1e-9);
    test.expectEyeAt(before);
}

// Anchoring raises the zoom. Past the maximum zoom, jumpTo would clamp it and the view would step
// back, so the anchor leaves the camera alone there.
TEST(TerrainCamera, AnchoringPastMaxZoomLeavesTheCameraAlone) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    // Anchoring on the plateau raises the zoom by ~0.15.
    test.map.setBounds(BoundOptions().withMaxZoom(10.05));
    const vec3 before = test.eye();

    test.map.anchorCenterOnTerrain();
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, 0.0, 0.001);
    EXPECT_NEAR(*camera.zoom, 10.0, 1e-9);
    test.expectEyeAt(before);

    // With room to zoom in, the same anchor goes through.
    test.map.setBounds(BoundOptions().withMaxZoom(util::DEFAULT_MAX_ZOOM));
    test.map.anchorCenterOnTerrain();
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 0.5);
    test.expectEyeAt(before);
}

// The same for the bounds: they would hold the centre back from where the anchor moves it.
TEST(TerrainCamera, AnchoringPastTheBoundsLeavesTheCameraAlone) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    // The anchor moves the centre ~1.7 km towards the camera, south here; the bounds end ~500 m
    // south of it.
    const LatLng center = *test.map.getCameraOptions({}).center;
    test.map.setBounds(BoundOptions().withLatLngBounds(LatLngBounds::hull(
        {center.latitude() - 0.0045, center.longitude() - 1.0}, {center.latitude() + 1.0, center.longitude() + 1.0})));
    const vec3 before = test.eye();

    test.map.anchorCenterOnTerrain();
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, 0.0, 0.001);
    EXPECT_NEAR(*camera.zoom, 10.0, 1e-9);
    EXPECT_NEAR(camera.center->latitude(), center.latitude(), 1e-9);
    EXPECT_NEAR(camera.center->longitude(), center.longitude(), 1e-9);
    test.expectEyeAt(before);
}

// A move across the antimeridian wraps the centre's longitude, which is no limit cutting it short.
TEST(TerrainCamera, AnchoringAcrossTheAntimeridianGoesThrough) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    // Looking west from just west of the antimeridian: the camera, and the anchor's move towards
    // it, are east of the centre.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 179.99}).withZoom(10.0).withBearing(270.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);

    test.map.anchorCenterOnTerrain();
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, plateauMeters, 0.5);
    EXPECT_LT(camera.center->longitude(), -179.9);
}

// Going back to sea level lowers the zoom. Past the minimum zoom the centre comes down where it is,
// at its zoom, as in gl-js, rather than stay up in the air over the flat map.
TEST(TerrainCamera, ReturnToSeaLevelAtMinZoomKeepsTheCentre) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    test.map.anchorCenterOnTerrain();
    const auto anchored = test.map.getCameraOptions({});
    ASSERT_NEAR(*anchored.centerAltitude, plateauMeters, 0.5);
    // Keeping the view would take the zoom back to 10.
    test.map.setBounds(BoundOptions().withMinZoom(10.05));

    test.map.getStyle().setTerrain(nullptr);
    EXPECT_NEAR(test.renderAndGetAltitude(1), 0.0, 0.001);
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.zoom, *anchored.zoom, 1e-9);
    EXPECT_NEAR(camera.center->latitude(), anchored.center->latitude(), 1e-9);
    EXPECT_NEAR(camera.center->longitude(), anchored.center->longitude(), 1e-9);
}

// A running transition re-applies the altitude it started with on every frame, so the return to
// sea level waits for it to end (here, to be cancelled), then keeps the view.
TEST(TerrainCamera, RemovingTerrainMidTransitionReturnsAfterIt) {
    TerrainCameraTest test{MapMode::Continuous};
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0).withCenterAltitude(plateauMeters));
    test.map.easeTo(CameraOptions().withBearing(90.0), AnimationOptions(Seconds(10)));

    test.map.getStyle().setTerrain(nullptr);
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 0.001);

    const vec3 before = test.eye();
    test.map.cancelTransitions();
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 0.001);
    test.expectEyeAt(before);
}

// A camera the app sets while the return to sea level waits is the app's to keep: the return
// comes first, from the camera being replaced, and must not move the new one afterwards.
TEST(TerrainCamera, CameraSetWhileTheReturnWaitsIsKept) {
    TerrainCameraTest test{MapMode::Continuous};
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0).withCenterAltitude(plateauMeters));
    test.map.easeTo(CameraOptions().withBearing(90.0), AnimationOptions(Seconds(10)));
    // The return waits for the ease.
    test.map.getStyle().setTerrain(nullptr);

    const LatLng target{47.3, 11.5};
    test.map.jumpTo(CameraOptions().withCenter(target).withZoom(12.0));
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, 0.0, 0.001);
    EXPECT_NEAR(*camera.zoom, 12.0, 1e-9);
    EXPECT_NEAR(camera.center->latitude(), target.latitude(), 1e-9);
    EXPECT_NEAR(camera.center->longitude(), target.longitude(), 1e-9);
}

// The same on a still map, where the return waits for the next render.
TEST(TerrainCamera, CameraSetBeforeTheNextStillRenderIsKept) {
    TerrainCameraTest test;
    test.map.setCenterClampedToGround(false);
    test.map.jumpTo(CameraOptions().withZoom(10.0));
    // Lets the renderer report the plateau under the centre.
    ASSERT_NEAR(test.renderAndGetAltitude(8), 0.0, 0.001);
    test.map.anchorCenterOnTerrain();
    test.map.getStyle().setTerrain(nullptr);

    const LatLng target{47.3, 11.5};
    test.map.jumpTo(CameraOptions().withCenter(target).withZoom(12.0));
    EXPECT_NEAR(test.renderAndGetAltitude(1), 0.0, 0.001);
    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.zoom, 12.0, 1e-9);
    EXPECT_NEAR(camera.center->latitude(), target.latitude(), 1e-9);
    EXPECT_NEAR(camera.center->longitude(), target.longitude(), 1e-9);
}

namespace {

// A flat Terrain-RGB tile at `meters`, a multiple of 0.1 m.
std::string makeDEMTile(double meters) {
    const auto value = static_cast<uint32_t>(std::lround((meters + 10000.0) * 10.0));
    PremultipliedImage image({demTileSize, demTileSize});
    for (uint32_t i = 0; i < demTileSize * demTileSize; ++i) {
        uint8_t* px = image.data.get() + i * 4;
        px[0] = static_cast<uint8_t>(value >> 16);
        px[1] = static_cast<uint8_t>(value >> 8);
        px[2] = static_cast<uint8_t>(value);
        px[3] = 255;
    }
    return encodePNG(image);
}

constexpr double westPlateauMeters = 2000.0;

// Continuous mode, so camera transitions run on the clock while frames render, with the
// clamp on. The z2 DEM tiles between 90°W and the prime meridian (x = 1) are a 2000 m
// plateau, the rest 1000 m, so a move west from Innsbruck crosses a step in the terrain.
struct TerrainTransitionTest {
    util::RunLoop loop;
    std::shared_ptr<StubFileSource> fileSource = std::make_shared<StubFileSource>(ResourceOptions::Default(),
                                                                                  ClientOptions());
    std::string lowTile = makeDEMTile(plateauMeters);
    std::string highTile = makeDEMTile(westPlateauMeters);
    HeadlessFrontend frontend{{256, 256}, 1};
    MapAdapter map;

    TerrainTransitionTest()
        : map(frontend,
              MapObserver::nullObserver(),
              fileSource,
              MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize())) {
        fileSource->tileResponse = [this](const Resource& resource) {
            const bool west = resource.tileData && resource.tileData->z == 2 && resource.tileData->x == 1;
            Response res;
            res.data = std::make_shared<std::string>(west ? highTile : lowTile);
            return res;
        };
        map.getStyle().loadJSON(terrainStyle);
        map.setCenterClampedToGround(true);
        map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(2.0).withPitch(60.0));
    }

    void renderFrame() {
        loop.runOnce();
        frontend.renderFrame();
    }

    double altitude() { return map.getCameraOptions({}).centerAltitude.value_or(0.0); }

    // Renders until the clamp has put the centre on the 1000 m plateau under Innsbruck.
    bool settleOnPlateau() {
        const auto deadline = Clock::now() + Seconds(10);
        while (Clock::now() < deadline) {
            renderFrame();
            if (std::abs(altitude() - plateauMeters) < 5.0) {
                return true;
            }
        }
        return false;
    }

    // Eases west onto the 2000 m plateau; `whileRunning` is called after every frame of the
    // transition. Returns once the transition has finished and a few more frames rendered.
    template <typename Fn>
    bool easeWest(Fn whileRunning) {
        bool finished = false;
        AnimationOptions animation(Milliseconds(1500));
        animation.transitionFinishFn = [&] {
            finished = true;
        };
        map.easeTo(CameraOptions().withCenter(westTarget), animation);

        const auto deadline = Clock::now() + Seconds(20);
        while (!finished && Clock::now() < deadline) {
            renderFrame();
            whileRunning(finished);
        }
        for (int i = 0; i < 10; ++i) {
            renderFrame();
        }
        return finished;
    }

    const LatLng westTarget{47.2692, -30.0};
};

} // namespace

// Across relief the height under the centre changes every frame of a camera transition. The
// clamp waits for the transition to end instead of cancelling it with a jump, then puts the
// centre on the ground it arrived over.
TEST(TerrainCamera, ClampWaitsForTransitionToEnd) {
    TerrainTransitionTest test;
    ASSERT_TRUE(test.settleOnPlateau());

    ASSERT_TRUE(test.easeWest([](bool) {}));

    const auto camera = test.map.getCameraOptions({});
    EXPECT_NEAR(camera.center->latitude(), test.westTarget.latitude(), 1e-6);
    EXPECT_NEAR(camera.center->longitude(), test.westTarget.longitude(), 1e-6);
    EXPECT_NEAR(*camera.centerAltitude, westPlateauMeters, 5.0);
}

// A terrain removed while the clamp waits for a transition takes the waiting height with it:
// once the transition ends, the centre returns to sea level and the clamp does not raise it
// back onto ground that is no longer drawn.
TEST(TerrainCamera, ClampDoesNotApplyAfterTerrainRemoval) {
    TerrainTransitionTest test;
    ASSERT_TRUE(test.settleOnPlateau());

    bool removedMidTransition = false;
    ASSERT_TRUE(test.easeWest([&](bool finished) {
        // Well over the 2000 m plateau, so the clamp has a new height waiting.
        if (!finished && !removedMidTransition && test.map.getCameraOptions({}).center->longitude() < -5.0) {
            test.map.getStyle().setTerrain(nullptr);
            removedMidTransition = true;
        }
    }));
    ASSERT_TRUE(removedMidTransition);

    EXPECT_NEAR(test.altitude(), 0.0, 0.001);
}

// A drape target is drawn into only by the source tiles that overlap its own tile, so the
// masks it draws follow those tiles and not every tile the source covers.
TEST(TerrainDrape, MasksAreDrawnOnlyForTilesOverlappingTheTarget) {
    const auto counts = drapeMasksOverFrames(60);
    ASSERT_GT(counts.targets, 0);
    EXPECT_GT(counts.drawn, 0);
    EXPECT_GT(counts.skipped, 0);
    // The source's tiles are coarser than the mesh or the same size, so a target overlaps a
    // handful of them at most.
    EXPECT_LE(counts.drawn, 4 * counts.targets)
        << counts.drawn << " masks over " << counts.targets << " targets, " << counts.skipped << " skipped";
}

namespace {

// A red fill over the whole world, draped on terrain from a DEM that goes down to zoom 10, so a
// zoom out asks for DEM tiles the view before it never loaded.
const char* drapedFillOverDeepDEMStyle = R"STYLE({
  "version": 8,
  "sources": {
    "dem": {
      "type": "raster-dem",
      "tiles": ["http://example.com/{z}-{x}-{y}.png"],
      "encoding": "mapbox",
      "maxzoom": 10,
      "tileSize": 512
    },
    "world": {
      "type": "geojson",
      "data": {
        "type": "Polygon",
        "coordinates": [[[-180, -85], [180, -85], [180, 85], [-180, 85], [-180, -85]]]
      }
    }
  },
  "terrain": {"source": "dem", "exaggeration": 1.0},
  "layers": [{"id": "world", "type": "fill", "source": "world", "paint": {"fill-color": "#ff0000"}}]
})STYLE";

// The share of the frame the red fill covers.
double redShare(const PremultipliedImage& image) {
    size_t red = 0;
    const size_t pixels = image.size.width * image.size.height;
    for (size_t i = 0; i < pixels; ++i) {
        const uint8_t* px = image.data.get() + i * 4;
        red += (px[0] > 200 && px[1] < 60 && px[2] < 60 && px[3] == 255) ? 1 : 0;
    }
    return static_cast<double>(red) / static_cast<double>(pixels);
}

// The frame last drawn. It is read inside the backend's scope: outside it no context is current,
// and the read returns an empty (all-zero) image whatever was drawn.
PremultipliedImage drawnFrame(HeadlessFrontend& frontend) {
    gfx::BackendScope scope{*frontend.getBackend()};
    return frontend.readStillImage();
}

} // namespace

// alpha-mobile#715: with terrain on, zooming out while the DEM server failed (503 for every DEM
// tile) turned the whole map black, and it stayed black. The DEM source then had no tile to
// render at all, and the terrain returned before meshing the new view: its tiles got no terrain
// drawable, and draped layers are drawn only through those, so nothing but the clear colour
// showed. The view is now meshed flat, at sea level, on the placeholder DEM while the DEM fails,
// and goes back to 3D once DEM tiles load again.
TEST(TerrainCamera, TheMapStillDrawsWhileTheDEMFails) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    bool demFails = false;
    test.fileSource->tileResponse = [&](const Resource&) {
        Response res;
        if (demFails) {
            res.error = std::make_unique<Response::Error>(Response::Error::Reason::Server, "503");
        } else {
            res.data = std::make_shared<std::string>(test.tile);
        }
        return res;
    };
    test.map.getStyle().loadJSON(drapedFillOverDeepDEMStyle);
    // Without prefetching: the close view would load the DEM tiles four zooms above it, and the
    // zoom out would find its centre's DEM tile loaded and drawn in 3D.
    test.map.setPrefetchZoomDelta(0);
    test.map.setCenterClampedToGround(true);
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.renderFrame();
            std::this_thread::sleep_for(Milliseconds(50));
        }
    };

    // Close in with the DEM answering: 3D, the centre on the plateau.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(6.0).withPitch(0.0));
    render(16);
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0);
    ASSERT_GT(redShare(drawnFrame(test.frontend)), 0.9);

    // The DEM fails, then the map zooms out to where no DEM tile was loaded.
    demFails = true;
    test.map.jumpTo(CameraOptions().withZoom(2.0));
    render(16);
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, flat";
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0) << "the centre is on the flat surface";

    // Close in, still failing, where no DEM was ever loaded: the flat tiles lie at sea level. The
    // placeholder DEM used to decode to -10000 m, which dropped them out of a close view.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{-33.8688, 151.2093}).withZoom(14.0));
    render(16);
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the flat tiles fill the view";

    // The DEM answers again: tiles that load are drawn in 3D.
    demFails = false;
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(3.0));
    render(16);
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9);
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0) << "back in 3D";
}

// alpha-mobile#715 with a Terrarium DEM. Tiles drawn flat before any DEM tile decoded hold sea level
// in the default (Mapbox) encoding, which decodes to about -32,500 m in Terrarium. Once a DEM tile
// decodes and the encoding is known, those flat tiles are rebuilt with a Terrarium placeholder;
// otherwise they sank out of a close view and showed black. The view straddles longitude 0: DEM
// tiles west of it (and any tile reaching across it) keep failing, the ones east of it load.
TEST(TerrainCamera, FlatTilesFollowTheDEMEncodingOnceKnown) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    // Terrarium decodes R * 256 + G + B / 256 - 32768, so a 1,000 m plateau is RGB(131, 232, 0).
    const std::string terrariumPlateau = makeFlatDEMTile(131, 232, 0);
    bool eastLoads = false;
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        const auto& tile = *resource.tileData;
        const bool east = tile.z > 0 && tile.x >= (1 << tile.z) / 2;
        if (eastLoads && east) {
            res.data = std::make_shared<std::string>(terrariumPlateau);
        } else {
            res.error = std::make_unique<Response::Error>(Response::Error::Reason::Server, "503");
        }
        return res;
    };
    std::string style = drapedFillOverDeepDEMStyle;
    const std::string mapbox = R"("encoding": "mapbox")";
    style.replace(style.find(mapbox), mapbox.size(), R"("encoding": "terrarium")");
    test.map.getStyle().loadJSON(style);
    test.map.setCenterClampedToGround(true);
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.renderFrame();
            std::this_thread::sleep_for(Milliseconds(50));
        }
    };

    // Close in, centred just west of longitude 0, every DEM request failing: drawn flat on the
    // placeholder made before the encoding is known.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, -0.001}).withZoom(14.0).withPitch(0.0));
    render(16);
    ASSERT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, flat";

    // The DEM east of longitude 0 answers: those tiles rise, and the Terrarium encoding is known.
    eastLoads = true;
    render(24);
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the flat tiles west of 0 are still in view";
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0) << "the centre is on the flat side";
}

// alpha-mobile#715: a close tilted view drawn flat at sea level while the DEM failed went black when
// the DEM came back. The ground then stood above the eye, and the clamp, which keeps the eye where it
// is and slides only the centre, left the camera inside the ground. The camera now rises with the
// ground, keeping its distance, pitch and bearing.
TEST(TerrainCamera, ATiltedViewRisesWithTheGroundWhenTheDEMRecovers) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    bool demFails = true;
    test.fileSource->tileResponse = [&](const Resource&) {
        Response res;
        if (demFails) {
            res.error = std::make_unique<Response::Error>(Response::Error::Reason::Server, "503");
        } else {
            res.data = std::make_shared<std::string>(test.tile);
        }
        return res;
    };
    test.map.getStyle().loadJSON(drapedFillOverDeepDEMStyle);
    test.map.setCenterClampedToGround(true);
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.renderFrame();
            std::this_thread::sleep_for(Milliseconds(50));
        }
    };
    const auto eyeMeters = [&] {
        const double mercatorToMeters = util::M2PI * util::EARTH_RADIUS_M * std::cos(util::deg2rad(47.2692));
        return test.eye()[2] * mercatorToMeters;
    };

    // Close in and tilted over the 1,000 m plateau while every DEM request fails: drawn flat.
    const CameraOptions view =
        CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(15.0).withPitch(60.0).withBearing(30.0);
    test.map.jumpTo(view);
    render(16);
    ASSERT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, flat";
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0);
    ASSERT_LT(eyeMeters(), plateauMeters) << "the plateau will stand above the eye";

    // The DEM answers again, the camera still.
    demFails = false;
    render(24);
    const CameraOptions camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, plateauMeters, 5.0) << "the camera rose with the ground";
    EXPECT_GT(eyeMeters(), plateauMeters) << "the eye is above the ground";
    EXPECT_NEAR(*camera.zoom, *view.zoom, 1e-6);
    EXPECT_NEAR(*camera.pitch, *view.pitch, 1e-6);
    EXPECT_NEAR(*camera.bearing, *view.bearing, 1e-6);
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, not black";
}

// alpha-mobile#715 on a device: a close tilted view raised onto a summit when its DEM loaded fell
// back to sea level on the next frame. Looking past the summit, the line of sight ran into a DEM
// tile that had only just come into view, read its missing data as 0 m, met "the ground" at sea
// level, and the clamp lowered the camera there. Here the world east of longitude 0 never answers;
// the camera stands on the plateau with its centre just west of it, looking east.
TEST(TerrainCamera, GroundStillLoadingAlongTheLineOfSightLeavesTheCameraWhereItIs) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    test.fileSource->tileResponse = [&](const Resource& resource) -> std::optional<Response> {
        const auto& tile = *resource.tileData;
        if (tile.z > 0 && tile.x >= (1 << tile.z) / 2) {
            return std::nullopt; // east of longitude 0: still loading
        }
        Response res;
        res.data = std::make_shared<std::string>(test.tile);
        return res;
    };
    test.map.setCenterClampedToGround(true);
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.renderFrame();
            std::this_thread::sleep_for(Milliseconds(50));
        }
    };

    // Well west of longitude 0: the line of sight meets the plateau at the centre.
    test.map.jumpTo(
        CameraOptions().withCenter(LatLng{47.2692, -10.0}).withZoom(6.0).withPitch(60.0).withBearing(90.0));
    render(16);
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0);

    // The centre a few metres short of the tiles still loading: past it, the line of sight runs
    // over ground with no height yet.
    const LatLng edge{47.2692, -0.0001};
    test.map.jumpTo(CameraOptions().withCenter(edge).withCenterAltitude(plateauMeters));
    render(16);
    const CameraOptions camera = test.map.getCameraOptions({});
    EXPECT_NEAR(*camera.centerAltitude, plateauMeters, 5.0) << "the camera did not drop to sea level";
    EXPECT_NEAR(camera.center->longitude(), edge.longitude(), 1e-6) << "nor did the centre slide";
}

// alpha-mobile#715 on a device: with the DEM failing, a close view asked for each failing z14 DEM
// tile about every second instead of backing off to 30 s. The tile was loaded several times over:
// the pyramid keyed DEM tiles by overscaled zoom, and the parent ascent from the failed tile made
// it again at each overscaled zoom down to its own, each with its own request and back-off. Here
// the DEM goes to zoom 2 and the view is at zoom 6, so its DEM tiles are shown overscaled.
TEST(TerrainCamera, AFailingDEMTileIsRequestedOnce) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    test.fileSource->tileResponse = [](const Resource&) {
        Response res;
        res.error = std::make_unique<Response::Error>(Response::Error::Reason::Server, "503");
        return res;
    };
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(6.0).withPitch(0.0));
    for (int i = 0; i < 16; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(50));
    }

    // The stub answers an open request again every millisecond, so a retry is not a new request.
    ASSERT_FALSE(test.fileSource->networkRequests.empty());
    for (const auto& [url, count] : test.fileSource->networkRequests) {
        EXPECT_EQ(count, 1) << url << " was requested by more than one tile";
    }
}

namespace {

// A DEM down to zoom 14, its tiles made from a height function, for terrain shaped around the camera,
// and a red fill over the whole world draped on it.
const char* shapedTerrainStyle = R"STYLE({
  "version": 8,
  "sources": {
    "dem": {
      "type": "raster-dem",
      "tiles": ["http://example.com/{z}-{x}-{y}.png"],
      "encoding": "mapbox",
      "maxzoom": 14,
      "tileSize": 512
    },
    "world": {
      "type": "geojson",
      "data": {
        "type": "Polygon",
        "coordinates": [[[-180, -85], [180, -85], [180, 85], [-180, 85], [-180, -85]]]
      }
    }
  },
  "terrain": {"source": "dem", "exaggeration": 1.0},
  "layers": [{"id": "world", "type": "fill", "source": "world", "paint": {"fill-color": "#ff0000"}}]
})STYLE";

// A Terrain-RGB tile whose texels are `height` (in metres, at a geographic position) sampled where
// the terrain reads them: texel i at i / size of the tile.
std::string makeShapedDEMTile(const Resource::TileData& tile, const std::function<double(const LatLng&)>& height) {
    constexpr uint32_t size = 256;
    PremultipliedImage image({size, size});
    const double scale = std::pow(2.0, tile.z);
    for (uint32_t row = 0; row < size; ++row) {
        for (uint32_t column = 0; column < size; ++column) {
            const Point<double> world{(tile.x + static_cast<double>(column) / size) * util::tileSize_D,
                                      (tile.y + static_cast<double>(row) / size) * util::tileSize_D};
            const double meters = height(Projection::unproject(world, scale));
            const auto value = static_cast<uint32_t>(std::lround((meters + 10000.0) * 10.0));
            uint8_t* px = image.data.get() + (row * size + column) * 4;
            px[0] = static_cast<uint8_t>(value >> 16);
            px[1] = static_cast<uint8_t>(value >> 8);
            px[2] = static_cast<uint8_t>(value);
            px[3] = 255;
        }
    }
    return encodePNG(image);
}

// Metres north of `origin`, along its meridian.
double metersNorthOf(const LatLng& point, const LatLng& origin) {
    return (point.latitude() - origin.latitude()) * 111195.0;
}

// Remembers whether the last frame asked for another one.
class FrameObserver : public MapObserver {
public:
    void onDidFinishRenderingFrame(const RenderFrameStatus& status) override {
        lastFrameNeedsRepaint = status.needsRepaint;
        ++frames;
    }
    bool lastFrameNeedsRepaint = true;
    int frames = 0;
};

} // namespace

// alpha-mobile#715 on a device: on a still close tilted view the centre altitude kept changing
// and the map never stopped repainting. The clamp followed the height where the line of sight met
// the ground, and raising the centre raises that line: with a ridge between the camera and the
// centre the line hit the ridge, the clamp rose to the hit, the line rose with it and hit higher
// up, until it cleared the ridge and met the ground at the centre, and the clamp dropped back
// there, round and round. The clamp now holds the ground under the centre, which no raise moves.
TEST(TerrainCamera, AStillCameraBeforeARidgeSettlesAndStopsRepainting) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    FrameObserver frames;
    TerrainCameraTest test{MapMode::Continuous, frames};
    const LatLng center{47.2692, 11.4041};
    // A 1000 m plateau, and across it, 100 to 250 m south of the centre (between it and the
    // camera, 540 m south and 311 m above it), a ridge 300 m higher.
    const auto height = [&](const LatLng& point) {
        const double north = metersNorthOf(point, center);
        return (north > -250.0 && north < -100.0) ? plateauMeters + 300.0 : plateauMeters;
    };
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        res.data = std::make_shared<std::string>(makeShapedDEMTile(*resource.tileData, height));
        return res;
    };
    test.map.getStyle().loadJSON(shapedTerrainStyle);
    test.map.setCenterClampedToGround(true);
    test.map.jumpTo(CameraOptions().withCenter(center).withZoom(15.0).withPitch(60.0).withBearing(0.0));

    // Loads, then settles: a frame that asks for no other.
    bool settled = false;
    for (int i = 0; i < 400 && !settled; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(10));
        settled = frames.frames > 0 && !frames.lastFrameNeedsRepaint;
    }
    ASSERT_TRUE(settled) << "the map kept repainting, the centre at "
                         << test.map.getCameraOptions({}).centerAltitude.value_or(0.0) << " m";
    const double altitude = *test.map.getCameraOptions({}).centerAltitude;
    EXPECT_NEAR(altitude, plateauMeters, 5.0) << "the centre is on the ground under it";

    // And stays settled.
    for (int i = 0; i < 20; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(10));
        EXPECT_FALSE(frames.lastFrameNeedsRepaint) << "frame " << i;
        EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, altitude, 0.001) << "frame " << i;
    }
}

namespace {

// The z14 DEM tile under (47.2692, 11.4041), and a centre 1100 m north of its south edge, so the
// ground under a camera at zoom 15, pitch 60 and bearing 0 (540 m south of the centre) is in the
// same tile.
struct OneTileView {
    static constexpr int z = 14;
    const Point<double> tile = Projection::project(LatLng{47.2692, 11.4041}, z);
    const double tileX = std::floor(tile.x);
    const double tileY = std::floor(tile.y);
    const LatLng southEdge = Projection::unproject({(tileX + 0.5) * util::tileSize_D, (tileY + 1) * util::tileSize_D},
                                                   std::pow(2.0, z));
    const double northY = tileY * util::tileSize_D;
    const LatLng northEdge = Projection::unproject({(tileX + 0.5) * util::tileSize_D, northY}, std::pow(2.0, z));
    const LatLng center{southEdge.latitude() + 1100.0 / 111195.0, southEdge.longitude()};
};

} // namespace

// alpha-mobile#715 on a device: a close tilted view drawn flat at sea level while its DEM failed
// could stay black once the DEM came back, depending on the order its tiles arrived in. With the
// camera inside the ground, the tile cover drops the DEM tiles that stand wholly above it, as their
// boxes lie above the view; the ground the camera is in was then read from whatever coarser tile
// still covered it, or not at all, and the camera stayed inside. Here the ground under the centre
// and the camera is a 1000 m plateau that ends just past the centre's tile, the sea beyond it in
// view, so the cover keeps the tiles over the sea and drops the plateau's.
TEST(TerrainCamera, ACameraInsideTheGroundRisesOutOfItWhenTheDEMRecovers) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    const OneTileView view;
    const auto height = [&](const LatLng& point) {
        return metersNorthOf(point, view.northEdge) < 100.0 ? plateauMeters : 0.0;
    };
    bool demFails = true;
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        if (demFails) {
            res.error = std::make_unique<Response::Error>(Response::Error::Reason::Server, "503");
        } else {
            res.data = std::make_shared<std::string>(makeShapedDEMTile(*resource.tileData, height));
        }
        return res;
    };
    test.map.getStyle().loadJSON(shapedTerrainStyle);
    test.map.setCenterClampedToGround(true);
    const auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            test.renderFrame();
            std::this_thread::sleep_for(Milliseconds(50));
        }
    };
    const auto eyeMeters = [&] {
        const double mercatorToMeters = util::M2PI * util::EARTH_RADIUS_M *
                                        std::cos(util::deg2rad(view.center.latitude()));
        return test.eye()[2] * mercatorToMeters;
    };

    test.map.jumpTo(CameraOptions().withCenter(view.center).withZoom(15.0).withPitch(60.0).withBearing(0.0));
    render(16);
    ASSERT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0);
    ASSERT_LT(eyeMeters(), plateauMeters) << "the plateau will stand above the eye";

    demFails = false;
    render(32);
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0) << "the camera rose with the ground";
    EXPECT_GT(eyeMeters(), plateauMeters) << "the eye is above the ground";
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, not black";
}

// The clamp keeps the camera, not only the centre, above the ground: where the ground rises towards
// the camera more steeply than the line of sight, the camera standing over the centre's ground was
// inside the slope behind it, and the map black. Here the ground under the camera, 540 m south of
// the centre, stands 500 m above the centre's, the camera 311 m above the centre.
TEST(TerrainCamera, TheClampKeepsTheCameraAboveASlopeBehindIt) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    const LatLng center{47.2692, 11.4041};
    // Level at 1000 m to 200 m south of the centre, then a step up to 1500 m.
    const auto height = [&](const LatLng& point) {
        return metersNorthOf(point, center) < -200.0 ? plateauMeters + 500.0 : plateauMeters;
    };
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        res.data = std::make_shared<std::string>(makeShapedDEMTile(*resource.tileData, height));
        return res;
    };
    test.map.getStyle().loadJSON(shapedTerrainStyle);
    test.map.setCenterClampedToGround(true);
    test.map.jumpTo(CameraOptions().withCenter(center).withZoom(15.0).withPitch(60.0).withBearing(0.0));
    for (int i = 0; i < 40; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(50));
    }

    const double mercatorToMeters = util::M2PI * util::EARTH_RADIUS_M * std::cos(util::deg2rad(center.latitude()));
    const double eye = test.eye()[2] * mercatorToMeters;
    EXPECT_GT(eye, plateauMeters + 500.0) << "the camera is above the slope behind it";
    EXPECT_GT(*test.map.getCameraOptions({}).centerAltitude, plateauMeters) << "the centre rose to lift it";
    EXPECT_GT(redShare(drawnFrame(test.frontend)), 0.9) << "the map is drawn, not black";
}

// alpha-mobile#715 on a device: at Mount Meron the centre altitude read -1,950 m and the camera went
// into the mountain, the map black. The public z14 DEM tile there has a row of texels at about
// -7,500 m across latitude 33.0, a data error, and the centre clamp sampled between it and the row
// above. Here the z14 DEM tile under the centre has such a row just south of it; the clamp keeps
// the centre on the plateau.
TEST(TerrainCamera, TheClampIgnoresARowOfBadTexelsInTheDEM) {
#if MLN_RENDER_BACKEND_METAL
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    TerrainCameraTest test{MapMode::Continuous};
    // The z14 tile under (47.2692, 11.4041); texel row i of its 256 lies at i / 256 of it.
    constexpr int z = 14;
    const double scale = std::pow(2.0, z);
    const Point<double> tile = Projection::project(LatLng{47.2692, 11.4041}, z);
    const auto rowLatitude = [&](double row) {
        return Projection::unproject({tile.x * util::tileSize_D, (std::floor(tile.y) + row / 256.0) * util::tileSize_D},
                                     scale)
            .latitude();
    };
    const double badRow = rowLatitude(121.0);
    // Between rows 120 and 121, as Meron's centre was.
    const LatLng center{rowLatitude(120.36), 11.4041};
    const auto height = [&](const LatLng& point) {
        return std::abs(point.latitude() - badRow) * 111195.0 < 1.0 ? -7500.0 : plateauMeters;
    };
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        res.data = std::make_shared<std::string>(makeShapedDEMTile(*resource.tileData, height));
        return res;
    };
    test.map.getStyle().loadJSON(shapedTerrainStyle);
    test.map.setCenterClampedToGround(true);
    test.map.jumpTo(CameraOptions().withCenter(center).withZoom(15.0).withPitch(60.0).withBearing(30.0));
    for (int i = 0; i < 40; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(50));
    }

    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, plateauMeters, 5.0) << "the centre is on the plateau";
}
