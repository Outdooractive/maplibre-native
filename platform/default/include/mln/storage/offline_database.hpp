#pragma once

#include <mln/storage/resource.hpp>
#include <mln/storage/offline.hpp>
#include <mln/util/tile_server_options.hpp>
#include <mln/util/exception.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/mapbox.hpp>
#include <mln/util/expected.hpp>

#include <list>
#include <map>
#include <memory>
#include <string>
#include <optional>

namespace mapbox {
namespace sqlite {
class Database;
class Statement;
class Query;
class Exception;
} // namespace sqlite
} // namespace mapbox

namespace mln {

class Response;
class TileID;

namespace util {
struct IOException;
} // namespace util

class OfflineDatabase {
public:
    OfflineDatabase(std::string path, const TileServerOptions& options);
    ~OfflineDatabase();

    void changePath(const std::string&);
    std::exception_ptr resetDatabase();

    std::optional<Response> get(const Resource&);

    // Return value is (inserted, stored size)
    std::pair<bool, uint64_t> put(const Resource&, const Response&);

    // Force Mapbox GL Native to revalidate tiles stored in the ambient
    // cache with the tile server before using them, making sure they
    // are the latest version. This is more efficient than cleaning the
    // cache because if the tile is considered valid after the server
    // lookup, it will not get downloaded again.
    std::exception_ptr invalidateAmbientCache();

    // Clear the tile cache, freeing resources. This operation can be
    // potentially slow because it will trigger a VACUUM on SQLite,
    // forcing the database to move pages on the filesystem.
    std::exception_ptr clearAmbientCache();

    expected<OfflineRegions, std::exception_ptr> listRegions();

    expected<std::optional<OfflineRegion>, std::exception_ptr> getRegion(const int64_t regionID);

    expected<OfflineRegion, std::exception_ptr> createRegion(const OfflineRegionDefinition&,
                                                             const OfflineRegionMetadata&);

    expected<OfflineRegions, std::exception_ptr> mergeDatabase(const std::string& sideDatabasePath);

    expected<OfflineRegions, std::exception_ptr> mergeTilepack(const std::string& sideDatabasePath, const int64_t regionID);

    expected<OfflineRegionMetadata, std::exception_ptr> updateMetadata(int64_t regionID, const OfflineRegionMetadata&);

    std::exception_ptr deleteRegion(OfflineRegion&&);
    std::exception_ptr invalidateRegion(int64_t regionID);

    /// Re-points a region at a new style generation and marks it for a refresh.
    ///
    /// The target definition is stored as the pending definition rather than replacing the live
    /// definition. Clients keep seeing the live definition until the refresh completes and
    /// promotes the pending one, so an interrupted refresh never exposes resources that have not
    /// been downloaded yet. The refresh fetches the region's stored resources again and overwrites
    /// them in place. It never marks them unusable, so the region stays readable offline while it
    /// runs.
    std::exception_ptr refreshRegion(int64_t regionID, const OfflineRegionDefinition&);

    /// Whether the region is marked for a refresh.
    bool getRegionRefresh(int64_t regionID);

    /// Clears the refresh marker once a refresh has completed and atomically promotes the pending
    /// definition to the live definition.
    std::exception_ptr clearRegionRefresh(int64_t regionID);

    /// The generation of the refresh currently running for the region, 0 when it is not refreshing.
    int64_t getRegionRefreshGeneration(int64_t regionID);

    /// The refresh generation a download should use for the region, 0 when it is not refreshing.
    ///
    /// Starts a new generation when the previous one is older than the tile lifetime, so a run
    /// resumed long after it was interrupted revalidates its resources instead of skipping them.
    int64_t acquireRegionRefreshGeneration(int64_t regionID);

    /// Whether the resource was already fetched for the region in the given refresh generation.
    bool isRegionResourceRefreshed(int64_t regionID, const Resource&, int64_t refreshGeneration);

    /// Starts the next refresh generation for a region that is refreshing, so resources fetched by
    /// the previous generation are fetched again. Returns the new generation, 0 when not refreshing.
    int64_t bumpRegionRefreshGeneration(int64_t regionID);

    // Return value is (response, stored size)
    std::optional<std::pair<Response, uint64_t>> getRegionResource(const Resource&);
    std::optional<int64_t> hasRegionResource(const Resource&);
    uint64_t putRegionResource(int64_t regionID, const Resource&, const Response&);
    void putRegionResources(int64_t regionID, const std::list<std::tuple<Resource, Response>>&, OfflineRegionStatus&);

    expected<OfflineRegionDefinition, std::exception_ptr> getRegionDefinition(int64_t regionID);

    /// The definition a region's download should use: the pending target definition while a
    /// refresh is in progress, otherwise the live definition.
    expected<OfflineRegionDefinition, std::exception_ptr> getRegionDownloadDefinition(int64_t regionID);

    expected<OfflineRegionStatus, std::exception_ptr> getRegionCompletedStatus(int64_t regionID);

    std::exception_ptr setMaximumAmbientCacheSize(uint64_t);
    void markUsedResources(int64_t regionID, const std::list<Resource>&);
    std::exception_ptr pack();
    void runPackDatabaseAutomatically(bool autopack_) { autopack = autopack_; }

    void reopenDatabaseReadOnly(bool readOnly);

    // Builds the offline-cache key for a resource. Exposed for testing.
    static std::string cacheKey(const Resource&);

private:
    void initialize();
    void handleError(const mapbox::sqlite::Exception&, const char* action);
    void handleError(const util::IOException&, const char* action);
    void handleError(const std::runtime_error& ex, const char* action);
    void handleError(const char* action);

    void removeExisting();
    void removeOldCacheTable();
    void createSchema();
    void migrateToVersion5();
    void migrateToVersion3();
    void migrateToVersion6();
    void migrateToVersion7();
    void migrateToVersion8();
    void migrateToVersion9();
    void cleanup();
    bool disabled();
    void vacuum();
    void checkFlags() const;

    mapbox::sqlite::Statement& getStatement(const char*);

    std::optional<std::pair<Response, uint64_t>> getTile(const Resource::TileData&);
    std::optional<int64_t> hasTile(const Resource::TileData&);
    bool putTile(const Resource::TileData&, const Response&, const std::string&, bool compressed);

    std::optional<std::pair<Response, uint64_t>> getResource(const Resource&);
    std::optional<int64_t> hasResource(const Resource&);
    bool putResource(const Resource&, const Response&, const std::string&, bool compressed);

    uint64_t putRegionResourceInternal(int64_t regionID, const Resource&, const Response&, int64_t refreshGeneration);

    std::optional<std::pair<Response, uint64_t>> getInternal(const Resource&);
    std::optional<int64_t> hasInternal(const Resource&);
    std::pair<bool, uint64_t> putInternal(const Resource&, const Response&, bool evict);

    // Return value is true iff the resource was previously unused by any other regions.
    bool markUsed(int64_t regionID, const Resource&, int64_t refreshGeneration);

    std::pair<int64_t, int64_t> getCompletedResourceCountAndSize(int64_t regionID);
    std::pair<int64_t, int64_t> getCompletedTileCountAndSize(int64_t regionID);

    std::string path;
    std::unique_ptr<mapbox::sqlite::Database> db;
    std::map<const char*, const std::unique_ptr<mapbox::sqlite::Statement>> statements;

    template <class T>
    T getPragma(const char*);

    uint64_t maximumAmbientCacheSize = util::DEFAULT_MAX_CACHE_SIZE;

    bool evict(uint64_t neededFreeSize, bool limitNumberOfResourcesToDelete);

    TileServerOptions tileServerOptions;

    // Lazily initializes currentAmbientCacheSize.
    std::exception_ptr initAmbientCacheSize();
    std::optional<uint64_t> currentAmbientCacheSize;

    bool autopack = true;
    bool readOnly = false;
};

} // namespace mln
