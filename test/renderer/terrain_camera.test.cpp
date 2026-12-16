#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/camera.hpp>
#include <mln/map/map_options.hpp>
#include <mln/math/angles.hpp>
#include <mln/style/style.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/image.hpp>
#include <mln/util/run_loop.hpp>
#include <mln/util/chrono.hpp>

#include <cmath>
#include <map>
#include <thread>

using namespace mln;

namespace {

constexpr uint32_t demTileSize = 64;
// Terrain-RGB encodes elevation as -10000 + (R * 65536 + G * 256 + B) * 0.1, so a flat
// 1000 m plateau is RGB(1, 173, 176): 65536 + 44288 + 176 = 110000.
constexpr double plateauMeters = 1000.0;

std::string makeFlatDEMTile(uint8_t r = 1, uint8_t g = 173, uint8_t b = 176) {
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

    explicit TerrainCameraTest(MapMode mode = MapMode::Static)
        : map(frontend,
              MapObserver::nullObserver(),
              fileSource,
              MapOptions().withMapMode(mode).withSize(frontend.getSize())) {
        fileSource->tileResponse = [this](const Resource&) {
            Response res;
            res.data = std::make_shared<std::string>(tile);
            return res;
        };
        map.getStyle().loadJSON(terrainStyle);
        map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(2.0).withPitch(60.0));
    }

    void renderFrame() {
        loop.runOnce();
        if (map.getMapOptions().mapMode() == MapMode::Continuous) {
            frontend.renderOnce(map);
        } else {
            frontend.render(map);
        }
    }

    double renderAndGetAltitude(int frames) {
        double altitude = 0.0;
        for (int i = 0; i < frames; ++i) {
            renderFrame();
            altitude = map.getCameraOptions({}).centerAltitude.value_or(0.0);
        }
        return altitude;
    }

    vec3 eye() const { return *map.getFreeCameraOptions().position; }
};

} // namespace

// The centre rides the terrain instead of sea level, so pitching over high ground does not
// leave the camera inside the hillside.
TEST(TerrainCamera, CentreRidesTheTerrainSurface) {
    TerrainCameraTest test;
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

// A clamp report during an animation must not end it. Each report did a jumpTo, and starting
// that instant transition finished the running one where it stood: a fly-to over terrain
// stopped in its first frames, short of its target.
TEST(TerrainCamera, ClampLeavesARunningAnimationToFinish) {
#if MLN_RENDER_BACKEND_METAL
    // Continuous headless rendering stalls on Metal on this branch, waiting for a command
    // buffer (Map.ContinuousRendering times out the same way); the test needs continuous
    // frames, so it runs on the other backends.
    GTEST_SKIP() << "continuous headless rendering stalls on Metal";
#endif
    // Continuous: a still render runs every transition to its end before drawing.
    TerrainCameraTest test{MapMode::Continuous};
    test.map.setCenterClampedToGround(true);

    // Tiles west of the antimeridian's opposite, x = 0 and 1 at z2, stand at 2000 m:
    // -10000 + (1 * 65536 + 212 * 256 + 192) * 0.1. Flying onto them makes the
    // clamp report mid-flight.
    const std::string higherTile = makeFlatDEMTile(1, 212, 192);
    test.fileSource->tileResponse = [&](const Resource& resource) {
        Response res;
        res.data = std::make_shared<std::string>(resource.tileData->x < 2 ? higherTile : test.tile);
        return res;
    };
    ASSERT_NEAR(test.renderAndGetAltitude(8), plateauMeters, 5.0);

    const LatLng target{47.2692, -20.0};
    AnimationOptions animation;
    animation.duration = Milliseconds(2000);
    test.map.easeTo(CameraOptions().withCenter(target), animation);
    for (int i = 0; i < 16; ++i) {
        test.renderFrame();
        std::this_thread::sleep_for(Milliseconds(100));
    }

    const CameraOptions camera = test.map.getCameraOptions({});
    EXPECT_NEAR(camera.center->longitude(), target.longitude(), 1e-6);
    EXPECT_NEAR(camera.center->latitude(), target.latitude(), 1e-6);
    // ...and the clamp resumes once the animation is over.
    EXPECT_NEAR(*camera.centerAltitude, 2000.0, 5.0);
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
    ASSERT_GT(redShare(test.frontend.readStillImage()), 0.9);

    // The DEM fails, then the map zooms out to where no DEM tile was loaded.
    demFails = true;
    test.map.jumpTo(CameraOptions().withZoom(2.0));
    render(16);
    EXPECT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the map is drawn, flat";
    EXPECT_NEAR(*test.map.getCameraOptions({}).centerAltitude, 0.0, 5.0) << "the centre is on the flat surface";

    // Close in, still failing, where no DEM was ever loaded: the flat tiles lie at sea level. The
    // placeholder DEM used to decode to -10000 m, which dropped them out of a close view.
    test.map.jumpTo(CameraOptions().withCenter(LatLng{-33.8688, 151.2093}).withZoom(14.0));
    render(16);
    EXPECT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the flat tiles fill the view";

    // The DEM answers again: tiles that load are drawn in 3D.
    demFails = false;
    test.map.jumpTo(CameraOptions().withCenter(LatLng{47.2692, 11.4041}).withZoom(3.0));
    render(16);
    EXPECT_GT(redShare(test.frontend.readStillImage()), 0.9);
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
    ASSERT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the map is drawn, flat";

    // The DEM east of longitude 0 answers: those tiles rise, and the Terrarium encoding is known.
    eastLoads = true;
    render(24);
    EXPECT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the flat tiles west of 0 are still in view";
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
    ASSERT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the map is drawn, flat";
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
    EXPECT_GT(redShare(test.frontend.readStillImage()), 0.9) << "the map is drawn, not black";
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
        if (tile.z > 0 && tile.x >= (1u << tile.z) / 2) {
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
