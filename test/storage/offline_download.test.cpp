#include <mln/test/map_adapter.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/fake_file_source.hpp>
#include <mln/test/stub_map_observer.hpp>
#include <mln/test/fixture_log_observer.hpp>
#include <mln/test/sqlite3_test_fs.hpp>

#include <mln/gfx/headless_frontend.hpp>
#include <mln/storage/offline.hpp>
#include <mln/storage/offline_database.hpp>
#include <mln/storage/offline_download.hpp>
#include <mln/storage/http_file_source.hpp>
#include <mln/text/glyph_range.hpp>
#include <mln/util/run_loop.hpp>
#include <mln/util/io.hpp>
#include <mln/util/compression.hpp>
#include <mln/util/string.hpp>

#include <mln/storage/sqlite3.hpp>
#include <gtest/gtest.h>

using namespace mln;
using namespace std::literals::string_literals;
using mapbox::sqlite::ResultCode;

#ifndef __QT__ // Qt doesn't expose the ability to register virtual file system handlers.
static constexpr const char* filename = "test/fixtures/offline_download/offline.db";
static constexpr const char* filename_test_fs = "file:test/fixtures/offline_download/offline.db?vfs=test_fs";

static void deleteDatabaseFiles() {
    // Delete leftover journaling files as well.
    util::deleteFile(filename);
    util::deleteFile(filename + "-wal"s);
    util::deleteFile(filename + "-journal"s);
}

static FixtureLog::Message warning(ResultCode code, const char* message) {
    return {EventSeverity::Warning, Event::Database, static_cast<int64_t>(code), message};
}
#endif

class MockObserver : public OfflineRegionObserver {
public:
    void statusChanged(OfflineRegionStatus status) override {
        if (statusChangedFn) statusChangedFn(status);
    }

    void responseError(Response::Error error) override {
        if (responseErrorFn) responseErrorFn(error);
    }

    std::function<void(OfflineRegionStatus)> statusChangedFn;
    std::function<void(Response::Error)> responseErrorFn;
};

class OfflineTest {
public:
    OfflineTest(const std::string& path = ":memory:")
        : db(path, TileServerOptions::MapTilerConfiguration()) {}

    util::RunLoop loop;
    StubFileSource fileSource;
    OfflineDatabase db;
    std::size_t size = 0;

    auto createRegion() {
        OfflineTilePyramidRegionDefinition definition{"", LatLngBounds::hull({1, 2}, {3, 4}), 5, 6, 1.0, true};
        OfflineRegionMetadata metadata;
        return db.createRegion(definition, metadata);
    }

    auto invalidateRegion(int64_t region) { return db.invalidateRegion(region); }

    Response response(const std::string& path) {
        Response result;
        result.data = std::make_shared<std::string>(util::read_file("test/fixtures/offline_download/"s + path));
        size_t uncompressed = result.data->size();
        size_t compressed = util::compress(*result.data).size();
        size += std::min(uncompressed, compressed);
        return result;
    }
};

TEST(OfflineDownload, NoSubresources) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("empty.style.json");
    };

    auto observer = std::make_unique<MockObserver>();

    bool expectsInactiveStatus = false;
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            if (!expectsInactiveStatus) {
                expectsInactiveStatus = true;
                EXPECT_EQ(OfflineRegionDownloadState::Active, status.downloadState);
                EXPECT_EQ(1u, status.completedResourceCount);
                EXPECT_EQ(test.size, status.completedResourceSize);
                EXPECT_TRUE(status.requiredResourceCountIsPrecise);
            } else {
                EXPECT_EQ(OfflineRegionDownloadState::Inactive, status.downloadState);
                EXPECT_EQ(1u, status.completedResourceCount);
                EXPECT_EQ(test.size, status.completedResourceSize);
                EXPECT_TRUE(status.requiredResourceCountIsPrecise);
                test.loop.stop();
            }
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, InlineSource) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("inline_source.style.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        const Resource::TileData& tile = *resource.tileData;
        EXPECT_EQ("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", tile.urlTemplate);
        EXPECT_EQ(1, tile.pixelRatio);
        EXPECT_EQ(0, tile.x);
        EXPECT_EQ(0, tile.y);
        EXPECT_EQ(0, tile.z);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(1u, status.completedTileCount);
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(test.size, status.completedResourceSize);
            EXPECT_TRUE(status.requiredResourceCountIsPrecise);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, RefreshResumeSkipsFetchedResources) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), definition) == nullptr);

    // Simulate a refresh that was interrupted after it fetched the style and its only tile.
    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource tile = Resource::tile(
        "http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);
    test.db.putRegionResource(region->getID(), style, test.response("inline_source.style.json"));
    test.db.putRegionResource(region->getID(), tile, test.response("0-0-0.vector.pbf"));

    bool requestedStyle = false;
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) {
        requestedStyle = true;
        return test.response("inline_source.style.json");
    };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return test.response("0-0-0.vector.pbf");
    };

    OfflineDownload download(region->getID(), definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(1u, status.completedTileCount);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // The style is revalidated so a deploy during the interruption is noticed; its content is
    // unchanged, so the tile fetched by the interrupted run is still skipped.
    EXPECT_TRUE(requestedStyle);
    EXPECT_FALSE(requestedTile);
}

TEST(OfflineDownload, RefreshResumeKeepsGenerationWhenStyleNotModified) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), definition) == nullptr);

    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource tile = Resource::tile(
        "http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);
    test.db.putRegionResource(region->getID(), style, test.response("inline_source.style.json"));
    test.db.putRegionResource(region->getID(), tile, test.response("0-0-0.vector.pbf"));

    bool requestedStyle = false;
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) {
        requestedStyle = true;
        Response response;
        response.notModified = true;
        return response;
    };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return test.response("0-0-0.vector.pbf");
    };

    OfflineDownload download(region->getID(), definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(1u, status.completedTileCount);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // A 304 confirms the stored style is still current, so the generation stays and the tile
    // fetched by the interrupted run is skipped.
    EXPECT_TRUE(requestedStyle);
    EXPECT_FALSE(requestedTile);
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), tile, 1));
}

TEST(OfflineDownload, RefreshResumeRestartsWhenStyleChanged) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), definition) == nullptr);

    // The interrupted run fetched the stylesheet before the last deploy; the stored copy differs
    // from the one the server serves now.
    auto oldStyle = test.response("inline_source.style.json");
    oldStyle.data = std::make_shared<std::string>(*oldStyle.data + "\n");
    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource tile = Resource::tile(
        "http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);
    test.db.putRegionResource(region->getID(), style, oldStyle);
    test.db.putRegionResource(region->getID(), tile, test.response("0-0-0.vector.pbf"));

    bool requestedStyle = false;
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) {
        requestedStyle = true;
        return test.response("inline_source.style.json");
    };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return test.response("0-0-0.vector.pbf");
    };

    OfflineDownload download(region->getID(), definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(1u, status.completedTileCount);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // The changed style starts a new generation, so the tile fetched by the earlier run is fetched
    // again instead of being skipped.
    EXPECT_TRUE(requestedStyle);
    EXPECT_TRUE(requestedTile);
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), tile, 2));
    EXPECT_FALSE(test.db.isRegionResourceRefreshed(region->getID(), tile, 1));
}

TEST(OfflineDownload, RefreshResumeRevalidatesChangedTileJSON) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), definition) == nullptr);

    const std::string styleData = R"({"version":8,"sources":{"water":{"type":"vector","url":"http://127.0.0.1:3000/tiles.json"}},"layers":[{"id":"fill","type":"fill","source":"water","source-layer":"water"}]})";
    const std::string oldTilesData = R"({"tilejson":"2.0.0","tiles":["http://127.0.0.1:3000/old/{z}-{x}-{y}.vector.pbf"],"minzoom":0,"maxzoom":0})";
    const std::string newTilesData = R"({"tilejson":"2.0.0","tiles":["http://127.0.0.1:3000/new/{z}-{x}-{y}.vector.pbf"],"minzoom":0,"maxzoom":0})";

    auto dataResponse = [](const std::string& data) {
        Response response;
        response.data = std::make_shared<std::string>(data);
        return response;
    };

    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource source = Resource::source("http://127.0.0.1:3000/tiles.json");
    const Resource oldTile = Resource::tile(
        "http://127.0.0.1:3000/old/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);

    // Simulate a refresh that was interrupted after it fetched the style, the TileJSON and its tile.
    test.db.putRegionResource(region->getID(), style, dataResponse(styleData));
    test.db.putRegionResource(region->getID(), source, dataResponse(oldTilesData));
    test.db.putRegionResource(region->getID(), oldTile, dataResponse("old tile"));

    bool requestedSource = false;
    bool requestedOldTile = false;
    bool requestedNewTile = false;
    test.fileSource.styleResponse = [&](const Resource&) { return dataResponse(styleData); };
    test.fileSource.sourceResponse = [&](const Resource&) {
        requestedSource = true;
        return dataResponse(newTilesData);
    };
    test.fileSource.tileResponse = [&](const Resource& resource) {
        const auto& templateURL = resource.tileData->urlTemplate;
        if (templateURL.find("/old/") != std::string::npos) requestedOldTile = true;
        if (templateURL.find("/new/") != std::string::npos) requestedNewTile = true;
        return dataResponse("tile");
    };

    OfflineDownload download(region->getID(), definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Inactive) {
            EXPECT_EQ(3u, status.completedResourceCount);
            EXPECT_EQ(1u, status.completedTileCount);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // The unchanged style preserves the generation until the changed TileJSON is seen; the source
    // change then starts the next generation so the old tile is not skipped and the new template
    // is requested.
    EXPECT_TRUE(requestedSource);
    EXPECT_FALSE(requestedOldTile);
    EXPECT_TRUE(requestedNewTile);
    const Resource newTile = Resource::tile(
        "http://127.0.0.1:3000/new/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);
    EXPECT_FALSE(test.db.isRegionResourceRefreshed(region->getID(), oldTile, 2));
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), source, 2));
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), newTile, 2));
}

TEST(OfflineDownload, RefreshResumeKeepsGenerationWhenTileJSONNotModified) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), definition) == nullptr);

    const std::string styleData = R"({"version":8,"sources":{"water":{"type":"vector","url":"http://127.0.0.1:3000/tiles.json"}},"layers":[{"id":"fill","type":"fill","source":"water","source-layer":"water"}]})";
    const std::string tilesData = R"({"tilejson":"2.0.0","tiles":["http://127.0.0.1:3000/old/{z}-{x}-{y}.vector.pbf"],"minzoom":0,"maxzoom":0})";

    auto dataResponse = [](const std::string& data) {
        Response response;
        response.data = std::make_shared<std::string>(data);
        return response;
    };

    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource source = Resource::source("http://127.0.0.1:3000/tiles.json");
    const Resource oldTile = Resource::tile(
        "http://127.0.0.1:3000/old/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);

    test.db.putRegionResource(region->getID(), style, dataResponse(styleData));
    test.db.putRegionResource(region->getID(), source, dataResponse(tilesData));
    test.db.putRegionResource(region->getID(), oldTile, dataResponse("old tile"));

    bool requestedSource = false;
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) { return dataResponse(styleData); };
    test.fileSource.sourceResponse = [&](const Resource&) {
        requestedSource = true;
        Response response;
        response.notModified = true;
        return response;
    };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return dataResponse("tile");
    };

    OfflineDownload download(region->getID(), definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Inactive) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // A 304 for the revalidated TileJSON keeps the generation, so the tile from the interrupted
    // run is still skipped.
    EXPECT_TRUE(requestedSource);
    EXPECT_FALSE(requestedTile);
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), source, 1));
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(region->getID(), oldTile, 1));
}

TEST(OfflineDownload, RefreshResumeAfterRestartKeepsLiveDefinitionUntilPromotion) {
    OfflineTest test;
    const OfflineTilePyramidRegionDefinition liveDefinition{
        "http://127.0.0.1:3000/style_live.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};
    const OfflineTilePyramidRegionDefinition targetDefinition{
        "http://127.0.0.1:3000/style_next.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};

    auto region = test.db.createRegion(liveDefinition, {});
    ASSERT_TRUE(region);
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), targetDefinition) == nullptr);

    // Simulate a process death after the first run stored the target style and its tile.
    const OfflineRegionDefinition downloadDefinition =
        test.db.getRegionDownloadDefinition(region->getID()).value();
    const Resource style = Resource::style("http://127.0.0.1:3000/style_next.json");
    const Resource tile = Resource::tile(
        "http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);
    test.db.putRegionResource(region->getID(), style, test.response("inline_source.style.json"));
    test.db.putRegionResource(region->getID(), tile, test.response("0-0-0.vector.pbf"));

    bool requestedStyle = false;
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) {
        requestedStyle = true;
        return test.response("inline_source.style.json");
    };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return test.response("0-0-0.vector.pbf");
    };

    OfflineDownload download(region->getID(), downloadDefinition, test.db, test.fileSource);

    auto styleURL = [](const OfflineRegionDefinition& definition) {
        return std::visit([](const auto& def) { return def.styleURL; }, definition);
    };
    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Active) {
            // The live definition is still the old one while the refresh runs.
            EXPECT_EQ("http://127.0.0.1:3000/style_live.json",
                      styleURL(test.db.getRegionDefinition(region->getID()).value()));
        }
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Inactive) {
            EXPECT_EQ("http://127.0.0.1:3000/style_next.json",
                      styleURL(test.db.getRegionDefinition(region->getID()).value()));
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    EXPECT_TRUE(requestedStyle);
    EXPECT_FALSE(requestedTile);
    EXPECT_FALSE(test.db.getRegionRefresh(region->getID()));
    EXPECT_EQ("http://127.0.0.1:3000/style_next.json",
              styleURL(test.db.getRegionDefinition(region->getID()).value()));
}

TEST(OfflineDownload, RefreshPromotesPendingDefinitionOnlyOnCompletion) {
    OfflineTest test;
    const OfflineTilePyramidRegionDefinition liveDefinition{
        "http://127.0.0.1:3000/style_live.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};
    const OfflineTilePyramidRegionDefinition targetDefinition{
        "http://127.0.0.1:3000/style_next.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};

    auto region = test.db.createRegion(liveDefinition, {});
    ASSERT_TRUE(region);
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), targetDefinition) == nullptr);

    auto styleURL = [](const OfflineRegionDefinition& definition) {
        return std::visit([](const auto& def) { return def.styleURL; }, definition);
    };
    EXPECT_EQ("http://127.0.0.1:3000/style_live.json",
              styleURL(test.db.getRegionDefinition(region->getID()).value()));
    EXPECT_EQ("http://127.0.0.1:3000/style_next.json",
              styleURL(test.db.getRegionDownloadDefinition(region->getID()).value()));

    OfflineDownload download(region->getID(),
                             test.db.getRegionDownloadDefinition(region->getID()).value(),
                             test.db,
                             test.fileSource);
    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style_next.json", resource.url);
        return test.response("empty.style.json");
    };

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Active) {
            // The live definition is not promoted before the refresh has completed.
            EXPECT_EQ("http://127.0.0.1:3000/style_live.json",
                      styleURL(test.db.getRegionDefinition(region->getID()).value()));
        }
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Inactive) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    EXPECT_FALSE(test.db.getRegionRefresh(region->getID()));
    EXPECT_EQ("http://127.0.0.1:3000/style_next.json",
              styleURL(test.db.getRegionDefinition(region->getID()).value()));
}

TEST(OfflineDownload, RefreshResumeRestartsExpiredGeneration) {
    const std::string path = "test/fixtures/offline_download/expired_refresh.db";
    util::deleteFile(path);
    util::deleteFile(path + "-journal");
    util::deleteFile(path + "-wal");

    const OfflineTilePyramidRegionDefinition definition{
        "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true};
    const Resource style = Resource::style("http://127.0.0.1:3000/style.json");
    const Resource tile = Resource::tile(
        "http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1.0, 0, 0, 0, Tileset::Scheme::XYZ);

    auto response = [](const char* file) {
        Response result;
        result.data = std::make_shared<std::string>(util::read_file(std::string("test/fixtures/offline_download/") + file));
        return result;
    };

    int64_t regionID;
    {
        OfflineDatabase db(path, TileServerOptions::MapTilerConfiguration());
        auto region = db.createRegion(definition, {});
        ASSERT_TRUE(region);
        regionID = region->getID();
        ASSERT_TRUE(db.refreshRegion(regionID, definition) == nullptr);
        db.putRegionResource(regionID, style, response("inline_source.style.json"));
        db.putRegionResource(regionID, tile, response("0-0-0.vector.pbf"));
        ASSERT_TRUE(db.isRegionResourceRefreshed(regionID, tile, 1));
    }

    {
        // Age the interrupted generation past the six-month lifetime.
        mapbox::sqlite::Database raw = mapbox::sqlite::Database::open(path, mapbox::sqlite::ReadWriteCreate);
        raw.setBusyTimeout(Milliseconds(1000));
        raw.exec("UPDATE regions SET refresh_generation_at = refresh_generation_at - " +
                 std::to_string(Seconds(60 * 60 * 24 * 200).count()));
    }

    OfflineTest test(path);
    bool requestedTile = false;
    test.fileSource.styleResponse = [&](const Resource&) { return response("inline_source.style.json"); };
    test.fileSource.tileResponse = [&](const Resource&) {
        requestedTile = true;
        return response("0-0-0.vector.pbf");
    };

    OfflineDownload download(regionID, definition, test.db, test.fileSource);

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete() && status.downloadState == OfflineRegionDownloadState::Inactive) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // Resuming an expired generation has to fetch the tile again although it was current in the
    // interrupted generation.
    EXPECT_TRUE(requestedTile);
    EXPECT_TRUE(test.db.isRegionResourceRefreshed(regionID, tile, 2));
    EXPECT_FALSE(test.db.isRegionResourceRefreshed(regionID, tile, 1));

    util::deleteFile(path);
    util::deleteFile(path + "-journal");
    util::deleteFile(path + "-wal");
}

TEST(OfflineDownload, RefreshMissingStyleKeepsLiveDefinitionAndMarker) {
    OfflineTest test;
    const OfflineTilePyramidRegionDefinition liveDefinition{
        "http://127.0.0.1:3000/style_live.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};
    const OfflineTilePyramidRegionDefinition targetDefinition{
        "http://127.0.0.1:3000/style_missing.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false};

    auto region = test.db.createRegion(liveDefinition, {});
    ASSERT_TRUE(region);
    ASSERT_TRUE(test.db.refreshRegion(region->getID(), targetDefinition) == nullptr);

    test.fileSource.styleResponse = [&](const Resource&) {
        Response response;
        response.error = std::make_unique<Response::Error>(Response::Error::Reason::NotFound, "Not Found");
        return response;
    };

    OfflineDownload download(region->getID(), targetDefinition, test.db, test.fileSource);

    bool sawError = false;
    bool stopped = false;
    auto observer = std::make_unique<MockObserver>();
    observer->responseErrorFn = [&](Response::Error error) {
        if (error.reason == Response::Error::Reason::NotFound) sawError = true;
    };
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.downloadState == OfflineRegionDownloadState::Inactive) {
            EXPECT_FALSE(status.complete());
            EXPECT_EQ(1u, status.requiredResourceCount);
            EXPECT_EQ(0u, status.completedResourceCount);
            stopped = true;
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    // A missing stylesheet fails the refresh instead of completing it: the old definition stays
    // live and the pending target stays queued for a later retry.
    EXPECT_TRUE(sawError);
    EXPECT_TRUE(stopped);
    EXPECT_TRUE(test.db.getRegionRefresh(region->getID()));
    EXPECT_EQ("http://127.0.0.1:3000/style_live.json",
              std::visit([](const auto& def) { return def.styleURL; }, test.db.getRegionDefinition(region->getID()).value()));
    EXPECT_EQ("http://127.0.0.1:3000/style_missing.json",
              std::visit([](const auto& def) { return def.styleURL; },
                         test.db.getRegionDownloadDefinition(region->getID()).value()));
}

TEST(OfflineDownload, GeoJSONSource) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("geojson_source.style.json");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/geojson.json", resource.url);
        return test.response("geojson.json");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(test.size, status.completedResourceSize);
            EXPECT_TRUE(status.requiredResourceCountIsPrecise);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, Activate) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("style.json");
    };

    test.fileSource.spriteImageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.png" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.png");
        return test.response("sprite.png");
    };

    test.fileSource.imageResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/radar.gif", resource.url);
        return test.response("radar.gif");
    };

    test.fileSource.spriteJSONResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.json" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.json");
        return test.response("sprite.json");
    };

    test.fileSource.glyphsResponse = [&](const Resource&) {
        return test.response("glyph.pbf");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/streets.json", resource.url);
        return test.response("streets.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        const Resource::TileData& tile = *resource.tileData;
        EXPECT_EQ("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", tile.urlTemplate);
        EXPECT_EQ(1, tile.pixelRatio);
        EXPECT_EQ(0, tile.x);
        EXPECT_EQ(0, tile.y);
        EXPECT_EQ(0, tile.z);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(status.completedTileCount, status.requiredTileCount);
            EXPECT_EQ(264u,
                      status.completedResourceCount); // 256 glyphs, 2 sprite images,
                                                      // 2 sprite jsons, 1 tile, 1
                                                      // style, source, image
            EXPECT_EQ(test.size, status.completedResourceSize);

            download.setState(OfflineRegionDownloadState::Inactive);
            OfflineRegionStatus computedStatus = download.getStatus();
            EXPECT_EQ(OfflineRegionDownloadState::Inactive, computedStatus.downloadState);
            EXPECT_EQ(status.requiredResourceCount, computedStatus.requiredResourceCount);
            EXPECT_EQ(status.requiredTileCount, computedStatus.requiredTileCount);
            EXPECT_EQ(status.completedResourceCount, computedStatus.completedResourceCount);
            EXPECT_EQ(status.completedResourceSize, computedStatus.completedResourceSize);
            EXPECT_EQ(status.completedTileCount, computedStatus.completedTileCount);
            EXPECT_EQ(status.completedTileSize, computedStatus.completedTileSize);
            EXPECT_TRUE(status.requiredResourceCountIsPrecise);

            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, ExcludeIdeographs) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("style.json");
    };

    test.fileSource.spriteImageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.png" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.png");
        return test.response("sprite.png");
    };

    test.fileSource.imageResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/radar.gif", resource.url);
        return test.response("radar.gif");
    };

    test.fileSource.spriteJSONResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.json" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.json");
        return test.response("sprite.json");
    };

    test.fileSource.glyphsResponse = [&](const Resource&) {
        return test.response("glyph.pbf");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/streets.json", resource.url);
        return test.response("streets.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        const Resource::TileData& tile = *resource.tileData;
        EXPECT_EQ("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", tile.urlTemplate);
        EXPECT_EQ(1, tile.pixelRatio);
        EXPECT_EQ(0, tile.x);
        EXPECT_EQ(0, tile.y);
        EXPECT_EQ(0, tile.z);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(status.completedTileCount, status.requiredTileCount);
            EXPECT_EQ(NON_IDEOGRAPH_GLYPH_RANGES_PER_FONT_STACK + 8u,
                      status.completedResourceCount); // glyph ranges, 2 sprite images,
                                                      // 2 sprite jsons, 1 tile, 1 style,
                                                      // source, image
            EXPECT_EQ(test.size, status.completedResourceSize);

            download.setState(OfflineRegionDownloadState::Inactive);
            OfflineRegionStatus computedStatus = download.getStatus();
            EXPECT_EQ(OfflineRegionDownloadState::Inactive, computedStatus.downloadState);
            EXPECT_EQ(status.requiredResourceCount, computedStatus.requiredResourceCount);
            EXPECT_EQ(status.requiredTileCount, computedStatus.requiredTileCount);
            EXPECT_EQ(status.completedResourceCount, computedStatus.completedResourceCount);
            EXPECT_EQ(status.completedResourceSize, computedStatus.completedResourceSize);
            EXPECT_EQ(status.completedTileCount, computedStatus.completedTileCount);
            EXPECT_EQ(status.completedTileSize, computedStatus.completedTileSize);
            EXPECT_TRUE(status.requiredResourceCountIsPrecise);

            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, DoesNotFloodTheFileSourceWithRequests) {
    OfflineTest test;
    FakeOnlineFileSource fileSource;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             fileSource);

    auto observer = std::make_unique<MockObserver>();

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);
    test.loop.runOnce();

    EXPECT_EQ(1u, fileSource.requests.size());

    fileSource.respond(Resource::Kind::Style, test.response("style.json"));
    test.loop.runOnce();

    EXPECT_EQ(*fileSource.getProperty(MAX_CONCURRENT_REQUESTS_KEY).getUint(), fileSource.requests.size());
}

TEST(OfflineDownload, GetStatusNoResources) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);
    OfflineRegionStatus status = download.getStatus();

    EXPECT_EQ(OfflineRegionDownloadState::Inactive, status.downloadState);
    EXPECT_EQ(0u, status.completedResourceCount);
    EXPECT_EQ(0u, status.completedResourceSize);
    EXPECT_EQ(1u, status.requiredResourceCount);
    EXPECT_EQ(0u, status.completedTileCount);
    EXPECT_EQ(0u, status.requiredTileCount);
    EXPECT_FALSE(status.requiredResourceCountIsPrecise);
    EXPECT_FALSE(status.complete());
}

TEST(OfflineDownload, GetStatusStyleComplete) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.db.putRegionResource(1, Resource::style("http://127.0.0.1:3000/style.json"), test.response("style.json"));

    OfflineRegionStatus status = download.getStatus();

    EXPECT_EQ(OfflineRegionDownloadState::Inactive, status.downloadState);
    EXPECT_EQ(1u, status.completedResourceCount);
    EXPECT_EQ(test.size, status.completedResourceSize);
    EXPECT_EQ(263u, status.requiredResourceCount);
    EXPECT_EQ(0u, status.completedTileCount);
    EXPECT_EQ(0u, status.requiredTileCount);
    EXPECT_FALSE(status.requiredResourceCountIsPrecise);
    EXPECT_FALSE(status.complete());
}

TEST(OfflineDownload, GetStatusStyleAndSourceComplete) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.db.putRegionResource(1, Resource::style("http://127.0.0.1:3000/style.json"), test.response("style.json"));

    test.db.putRegionResource(1, Resource::source("http://127.0.0.1:3000/streets.json"), test.response("streets.json"));

    OfflineRegionStatus status = download.getStatus();

    EXPECT_EQ(OfflineRegionDownloadState::Inactive, status.downloadState);
    EXPECT_EQ(2u, status.completedResourceCount);
    EXPECT_EQ(test.size, status.completedResourceSize);
    EXPECT_EQ(264u, status.requiredResourceCount);
    EXPECT_EQ(0u, status.completedTileCount);
    EXPECT_EQ(1u, status.requiredTileCount);
    EXPECT_TRUE(status.requiredResourceCountIsPrecise);
    EXPECT_FALSE(status.complete());
}

TEST(OfflineDownload, RequestError) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource&) {
        Response response;
        response.error = std::make_unique<Response::Error>(Response::Error::Reason::Connection, "connection error");
        return response;
    };

    auto observer = std::make_unique<MockObserver>();

    observer->responseErrorFn = [&](Response::Error error) {
        EXPECT_EQ(Response::Error::Reason::Connection, error.reason);
        EXPECT_EQ("connection error", error.message);
        test.loop.stop();
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, RequestErrorsAreRetried) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource&) {
        test.fileSource.styleResponse = [&](const Resource&) {
            return test.response("empty.style.json");
        };

        Response response;
        response.error = std::make_unique<Response::Error>(Response::Error::Reason::Connection, "connection error");
        return response;
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(1u, status.completedResourceCount);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, WithPreviouslyExistingTile) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("inline_source.style.json");
    };

    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 0, 0, 0, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(2u, status.completedResourceCount);
            EXPECT_EQ(test.size, status.completedResourceSize);
            EXPECT_TRUE(status.requiredResourceCountIsPrecise);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, ReactivatePreviouslyCompletedDownload) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("inline_source.style.json");
    };

    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 0, 0, 0, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    OfflineDownload redownload(region->getID(),
                               OfflineTilePyramidRegionDefinition(
                                   "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                               test.db,
                               test.fileSource);

    std::vector<OfflineRegionStatus> statusesAfterReactivate;

    observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        statusesAfterReactivate.push_back(status);
        if (status.complete()) {
            test.loop.stop();
        }
    };

    redownload.setObserver(std::move(observer));
    redownload.setState(OfflineRegionDownloadState::Active);

    test.loop.run();

    ASSERT_EQ(4u, statusesAfterReactivate.size());

    EXPECT_EQ(OfflineRegionDownloadState::Active, statusesAfterReactivate[0].downloadState);
    EXPECT_FALSE(statusesAfterReactivate[0].requiredResourceCountIsPrecise);
    EXPECT_EQ(1u, statusesAfterReactivate[0].requiredResourceCount);
    EXPECT_EQ(0u, statusesAfterReactivate[0].completedResourceCount);

    EXPECT_EQ(OfflineRegionDownloadState::Active, statusesAfterReactivate[1].downloadState);
    EXPECT_TRUE(statusesAfterReactivate[1].requiredResourceCountIsPrecise);
    EXPECT_EQ(2u, statusesAfterReactivate[1].requiredResourceCount);
    EXPECT_EQ(1u, statusesAfterReactivate[1].completedResourceCount);

    EXPECT_EQ(OfflineRegionDownloadState::Active, statusesAfterReactivate[2].downloadState);
    EXPECT_TRUE(statusesAfterReactivate[2].requiredResourceCountIsPrecise);
    EXPECT_EQ(2u, statusesAfterReactivate[2].requiredResourceCount);
    EXPECT_EQ(2u, statusesAfterReactivate[2].completedResourceCount);
}

TEST(OfflineDownload, Deactivate) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("mapbox_source.style.json");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.downloadState == OfflineRegionDownloadState::Inactive) {
            test.loop.stop();
        } else {
            download.setState(OfflineRegionDownloadState::Inactive);
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

TEST(OfflineDownload, AllOfflineRequestsHaveLowPriorityAndOfflineUsage) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("style.json");
    };

    test.fileSource.spriteImageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("sprite.png");
    };

    test.fileSource.imageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("radar.gif");
    };

    test.fileSource.spriteJSONResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("sprite.json");
    };

    test.fileSource.glyphsResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("glyph.pbf");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("streets.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
}

#ifndef __QT__ // Qt doesn't expose the ability to register virtual file system handlers.
TEST(OfflineDownload, DiskFull) {
    FixtureLog log;
    deleteDatabaseFiles();
    test::SQLite3TestFS fs;

    OfflineTest test{filename_test_fs};
    EXPECT_EQ(0u, log.uncheckedCount());

    auto region = test.createRegion();
    ASSERT_TRUE(region);
    EXPECT_EQ(0u, log.uncheckedCount());

    // Simulate a full disk.
    fs.setWriteLimit(8192);

    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
                             test.db,
                             test.fileSource);

    bool hasRequestedStyle = false;

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        hasRequestedStyle = true;
        return test.response("empty.style.json");
    };

    auto observer = std::make_unique<MockObserver>();

    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        EXPECT_EQ(OfflineRegionDownloadState::Active, status.downloadState);
        EXPECT_EQ(0u, status.completedResourceCount);
        EXPECT_EQ(0u, status.completedResourceSize);
        EXPECT_EQ(hasRequestedStyle, status.requiredResourceCountIsPrecise);
        EXPECT_FALSE(status.complete());

        if (hasRequestedStyle) {
            EXPECT_EQ(1u,
                      log.count(warning(ResultCode::Full, "Can't write region resources: database or disk is full")));
            EXPECT_EQ(0u, log.uncheckedCount());
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
    EXPECT_EQ(0u, log.uncheckedCount());
}

// Test verifies that resource requests for invalidated region don't
// have Resource::Usage::Offline tag set.
TEST(OfflineDownload, ResourceOfflineUsageUnset) {
    deleteDatabaseFiles();
    test::SQLite3TestFS fs;

    OfflineTest test{filename_test_fs};
    auto region = test.createRegion();
    ASSERT_TRUE(region);

    OfflineDownload download(
        region->getID(),
        OfflineTilePyramidRegionDefinition(
            "http://127.0.0.1:3000/inline_source.style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, false),
        test.db,
        test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("inline_source.style.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.priority == Resource::Priority::Low);
        EXPECT_TRUE(resource.usage == Resource::Usage::Offline);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            // Once download completes, invalidate region and try rendering map.
            // Resource requests must not have Offline usage tag.
            ASSERT_FALSE(test.invalidateRegion(region->getID()));
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);
    test.loop.run();

    std::shared_ptr<StubFileSource> stubfileSource = std::make_shared<StubFileSource>();
    stubfileSource->styleResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.usage != Resource::Usage::Offline);
        return test.response("inline_source.style.json");
    };

    stubfileSource->tileResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.usage != Resource::Usage::Offline);
        return test.response("0-0-0.vector.pbf");
    };

    StubMapObserver mapObserver;
    mapObserver.didFinishRenderingFrameCallback = [&](MapObserver::RenderFrameStatus status) {
        if (status.mode == MapObserver::RenderMode::Full) {
            test.loop.stop();
        }
    };

    HeadlessFrontend frontend{1};
    MapAdapter map{frontend,
                   mapObserver,
                   stubfileSource,
                   MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize())};

    map.getStyle().loadURL("http://127.0.0.1:3000/inline_source.style.json");
    map.jumpTo(CameraOptions().withCenter(LatLng{0.0, 0.0}).withZoom(0));
    test.loop.run();
}
#endif // __QT__

// Test verifies that resource batch buffer is cleared at loading interrupt.
TEST(OfflineDownload, InterruptAndResume) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("style.json");
    };

    test.fileSource.spriteImageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.png" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.png");
        return test.response("sprite.png");
    };

    test.fileSource.imageResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/radar.gif", resource.url);
        return test.response("radar.gif");
    };

    test.fileSource.spriteJSONResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.json" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.json");
        return test.response("sprite.json");
    };

    test.fileSource.glyphsResponse = [&](const Resource&) {
        return test.response("glyph.pbf");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/streets.json", resource.url);
        return test.response("streets.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        const Resource::TileData& tile = *resource.tileData;
        EXPECT_EQ("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", tile.urlTemplate);
        EXPECT_EQ(1, tile.pixelRatio);
        EXPECT_EQ(0, tile.x);
        EXPECT_EQ(0, tile.y);
        EXPECT_EQ(0, tile.z);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();
    bool interrupted = false;
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (!interrupted && status.completedResourceCount > 0) {
            interrupted = true;
            assert(!status.complete());
            test.loop.schedule([&]() {
                download.setState(OfflineRegionDownloadState::Inactive);
                test.loop.stop();
            });
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);
    test.loop.run();

    auto newObserver = std::make_unique<MockObserver>();
    newObserver->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_EQ(status.completedTileCount, status.requiredTileCount);
            EXPECT_EQ(264u,
                      status.completedResourceCount); // 256 glyphs, 2 sprite images,
                                                      // 2 sprite jsons, 1 tile, 1
                                                      // style, source, image
            test.loop.stop();
        }
    };

    download.setObserver(std::move(newObserver));
    download.setState(OfflineRegionDownloadState::Active);
    test.loop.run();
}

TEST(OfflineDownload, NoFreezingOnCachedTilesAndNewStyle) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 1.0, 1.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.setProperty(MAX_CONCURRENT_REQUESTS_KEY, 2u);
    test.fileSource.styleResponse = [&](const Resource&) {
        return test.response("inline_source.style.json");
    };
    // Number of resources must exceed MAX_CONCURRENT_REQUESTS_KEY
    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 0, 0, 1, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));
    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 0, 1, 1, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));
    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 1, 0, 1, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));
    test.db.put(Resource::tile("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", 1, 1, 1, 1, Tileset::Scheme::XYZ),
                test.response("0-0-0.vector.pbf"));

    auto observer = std::make_unique<MockObserver>();
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
    // Passes if does not freeze.
}

TEST(OfflineDownload, NoFreezingOnNotFoundError) {
    OfflineTest test;
    auto region = test.createRegion();
    ASSERT_TRUE(region);
    OfflineDownload download(region->getID(),
                             OfflineTilePyramidRegionDefinition(
                                 "http://127.0.0.1:3000/style.json", LatLngBounds::world(), 0.0, 0.0, 1.0, true),
                             test.db,
                             test.fileSource);

    test.fileSource.styleResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/style.json", resource.url);
        return test.response("style.json");
    };

    test.fileSource.spriteImageResponse = [&](const Resource& resource) {
        EXPECT_TRUE(resource.url == "http://127.0.0.1:3000/sprite.png" ||
                    resource.url == "http://127.0.0.1:3000/sprite@2x.png");
        return test.response("sprite.png");
    };

    test.fileSource.imageResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/radar.gif", resource.url);
        return test.response("radar.gif");
    };

    test.fileSource.spriteJSONResponse = [&](const Resource&) {
        Response response;
        response.error = std::make_unique<Response::Error>(Response::Error::Reason::NotFound);
        return response;
    };

    test.fileSource.glyphsResponse = [&](const Resource&) {
        return test.response("glyph.pbf");
    };

    test.fileSource.sourceResponse = [&](const Resource& resource) {
        EXPECT_EQ("http://127.0.0.1:3000/streets.json", resource.url);
        return test.response("streets.json");
    };

    test.fileSource.tileResponse = [&](const Resource& resource) {
        const Resource::TileData& tile = *resource.tileData;
        EXPECT_EQ("http://127.0.0.1:3000/{z}-{x}-{y}.vector.pbf", tile.urlTemplate);
        EXPECT_EQ(1, tile.pixelRatio);
        EXPECT_EQ(0, tile.x);
        EXPECT_EQ(0, tile.y);
        EXPECT_EQ(0, tile.z);
        return test.response("0-0-0.vector.pbf");
    };

    auto observer = std::make_unique<MockObserver>();
    bool errorReported = false;
    observer->responseErrorFn = [&](Response::Error error) {
        EXPECT_EQ(Response::Error::Reason::NotFound, error.reason);
        errorReported = true;
    };
    observer->statusChangedFn = [&](OfflineRegionStatus status) {
        if (status.complete()) {
            EXPECT_TRUE(errorReported);
            test.loop.stop();
        }
    };

    download.setObserver(std::move(observer));
    download.setState(OfflineRegionDownloadState::Active);

    test.loop.run();
    // Passes if does not freeze.
}
