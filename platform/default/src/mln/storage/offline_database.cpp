#include <mln/storage/offline_database.hpp>
#include <mln/storage/response.hpp>
#include <mln/storage/sqlite3.hpp>
#include <mln/util/compression.hpp>
#include <mln/util/io.hpp>
#include <mln/util/string.hpp>
#include <mln/util/chrono.hpp>
#include <mln/util/logging.hpp>
#include <mln/util/tile_server_options.hpp>

#include <mln/storage/merge_sideloaded.hpp>
#include <mln/storage/merge_tilepack.hpp>
#include <mln/storage/offline_schema.hpp>

#include <algorithm>

namespace mln {

namespace {

// A refresh generation older than the global tile lifetime would skip resources that are due
// for revalidation, so resuming it starts a new generation instead.
constexpr Seconds kRefreshGenerationLifetime = Seconds(60 * 60 * 24 * 30 * 6);

} // namespace

// Single-point transformer for offline storage keys. For sources where the URL is
// not enough to guarantee uniqueness (eg. PMTiles where all requests resolve to
// the same URL), this function creates a synthetic key based on the requested
// data range. Can be expanded in the future to accommodate other formats.
std::string OfflineDatabase::cacheKey(const Resource& resource) {
    if (!resource.dataRange) return resource.url;
    const auto sep = resource.url.find('?') == std::string::npos ? '?' : '&';
    return resource.url + sep + "_mlnRange=" + std::to_string(resource.dataRange->first) + "-" +
           std::to_string(resource.dataRange->second);
}

OfflineDatabase::OfflineDatabase(std::string path_, const TileServerOptions& options)
    : path(std::move(path_)),
      tileServerOptions(options) {
    try {
        initialize();
    } catch (...) {
        handleError("open database");
    }
    // Assume that we can't open the database right now and work with an empty database object.
}

OfflineDatabase::~OfflineDatabase() {
    cleanup();
}

void OfflineDatabase::initialize() {
    assert(!db);
    assert(statements.empty());

    if (readOnly) {
        db = std::make_unique<mapbox::sqlite::Database>(mapbox::sqlite::Database::open(path, mapbox::sqlite::ReadOnly));

        db->setBusyTimeout(Milliseconds::max());
        db->exec("PRAGMA foreign_keys = ON");

        return;
    }

    db = std::make_unique<mapbox::sqlite::Database>(
        mapbox::sqlite::Database::open(path, mapbox::sqlite::ReadWriteCreate));
    db->setBusyTimeout(Milliseconds::max());
    db->exec("PRAGMA foreign_keys = ON");

    const auto userVersion = getPragma<int64_t>("PRAGMA user_version");
    switch (userVersion) {
        case 0:
        case 1:
            // Newly created database, or old cache-only database; remove old table if it exists.
            removeOldCacheTable();
            createSchema();
            return;
        case 2:
            migrateToVersion3();
            // fall through
        case 3:
            // Removed migration, see below.
            // fall through
        case 4:
            migrateToVersion5();
            // fall through
        case 5:
            migrateToVersion6();
            // fall through
        case 6:
            migrateToVersion7();
            // fall through
        case 7:
            migrateToVersion8();
            // fall through
        case 8:
            migrateToVersion9();
            // fall through
        case 9:
            // Happy path; we're done
            return;
        default:
            // Downgrade: delete the database and try to reinitialize.
            removeExisting();
            initialize();
    }
}

void OfflineDatabase::changePath(const std::string& path_) {
    Log::Info(Event::Database, "Changing the database path to " + path_);
    cleanup();
    path = path_;
    initialize();
}

void OfflineDatabase::cleanup() {
    // Deleting these SQLite objects may result in exceptions
    try {
        statements.clear();
        db.reset();
    } catch (...) {
        handleError("close database");
    }
}

bool OfflineDatabase::disabled() {
    if (maximumAmbientCacheSize) {
        return false;
    }

    auto regions = listRegions();
    return !regions || regions.value().empty();
}

void OfflineDatabase::handleError(const mapbox::sqlite::Exception& ex, const char* action) {
    if (ex.code == mapbox::sqlite::ResultCode::NotADB || ex.code == mapbox::sqlite::ResultCode::Corrupt ||
        (ex.code == mapbox::sqlite::ResultCode::ReadOnly &&
         ex.extendedCode == mapbox::sqlite::ExtendedResultCode::ReadOnlyDBMoved)) {
        // The database was corruped, moved away, or deleted. We're going to
        // start fresh with a clean slate for the next operation.
        Log::Error(Event::Database, static_cast<int>(ex.code), std::string("Can't ") + action + ": " + ex.what());
        try {
            removeExisting();
        } catch (const util::IOException& ioEx) {
            handleError(ioEx, action);
        }
    } else {
        // We treat the error as temporary, and pretend we have an inaccessible DB.
        Log::Warning(Event::Database, static_cast<int>(ex.code), std::string("Can't ") + action + ": " + ex.what());
    }
}

void OfflineDatabase::handleError(const util::IOException& ex, const char* action) {
    // We failed to delete the database file.
    Log::Error(Event::Database, ex.code, std::string("Can't ") + action + ": " + ex.what());
}

void OfflineDatabase::handleError(const std::runtime_error& ex, const char* action) {
    Log::Error(Event::Database, std::string("Can't ") + action + ": " + ex.what());
}

void OfflineDatabase::handleError(const char* action) {
    // Note: mbgl-defined exceptions must be handled first.
    try {
        throw;
    } catch (const mapbox::sqlite::Exception& ex) {
        handleError(ex, action);
    } catch (const util::IOException& ex) {
        handleError(ex, action);
    } catch (const std::runtime_error& ex) {
        handleError(ex, action);
    } catch (...) {
        assert(false);
        Log::Error(Event::Database, std::string("Can't ") + action);
    }
}

void OfflineDatabase::removeExisting() {
    Log::Warning(Event::Database, "Removing existing offline database");

    const auto filename = db ? db->getFilename() : path;
    statements.clear();
    db.reset();

    if (!filename.empty()) {
        util::deleteFile(filename);
    }
}

void OfflineDatabase::removeOldCacheTable() {
    assert(db);
    checkFlags();

    db->exec("DROP TABLE IF EXISTS http_cache");
    if (autopack) vacuum();
}

void OfflineDatabase::createSchema() {
    assert(db);
    checkFlags();

    vacuum();

    if (tileServerOptions.useWalJournal()) {
        Log::Debug(Event::Database, "Using journal_mode=WAL in the offline db");
        db->exec("PRAGMA journal_mode = WAL");
        db->exec("PRAGMA synchronous = NORMAL");
        db->exec("PRAGMA temp_store = MEMORY");
    }
    else {
        Log::Debug(Event::Database, "Using journal_mode=DELETE in the offline db");
        db->exec("PRAGMA journal_mode = DELETE");
        db->exec("PRAGMA synchronous = FULL");
    }

    db->exec("PRAGMA auto_vacuum = INCREMENTAL");
    db->exec("PRAGMA page_size = 4096"); // Actually the default

    mapbox::sqlite::Transaction transaction(*db);
    db->exec(offlineDatabaseSchema);
    db->exec("PRAGMA user_version = 9");
    transaction.commit();
}

void OfflineDatabase::migrateToVersion3() {
    assert(db);
    checkFlags();

    vacuum();
    db->exec("PRAGMA user_version = 3");
}

// Schema version 4 was WAL journal + NORMAL sync. It was reverted during pre-
// release development and the migration was removed entirely to avoid potential
// conflicts from quickly (and needlessly) switching journal and sync modes.
//
// See: https://github.com/mapbox/mapbox-gl-native/pull/6320

void OfflineDatabase::migrateToVersion5() {
    assert(db);
    checkFlags();

    db->exec("PRAGMA journal_mode = DELETE");
    db->exec("PRAGMA synchronous = FULL");
    db->exec("PRAGMA user_version = 5");
}

void OfflineDatabase::migrateToVersion6() {
    assert(db);
    checkFlags();

    mapbox::sqlite::Transaction transaction(*db);
    db->exec(
        "ALTER TABLE resources ADD COLUMN must_revalidate INTEGER NOT NULL "
        "DEFAULT 0");
    db->exec(
        "ALTER TABLE tiles ADD COLUMN must_revalidate INTEGER NOT NULL DEFAULT "
        "0");
    db->exec("PRAGMA user_version = 6");
    transaction.commit();
}

void OfflineDatabase::migrateToVersion7() {
    assert(db);
    checkFlags();

    // There is no evident change between v6 and v7
    mapbox::sqlite::Transaction transaction(*db);
    db->exec("PRAGMA user_version = 7");
    transaction.commit();
}

void OfflineDatabase::migrateToVersion8() {
    assert(db);
    checkFlags();

    mapbox::sqlite::Transaction transaction(*db);
    db->exec(
        "ALTER TABLE regions ADD COLUMN refresh INTEGER NOT NULL DEFAULT 0");
    db->exec("PRAGMA user_version = 8");
    transaction.commit();
}

void OfflineDatabase::migrateToVersion9() {
    assert(db);
    checkFlags();

    mapbox::sqlite::Transaction transaction(*db);
    db->exec(
        "ALTER TABLE regions ADD COLUMN refresh_generation INTEGER NOT NULL "
        "DEFAULT 0");
    db->exec(
        "ALTER TABLE regions ADD COLUMN pending_definition TEXT");
    db->exec(
        "ALTER TABLE regions ADD COLUMN refresh_generation_at INTEGER NOT NULL "
        "DEFAULT 0");
    db->exec(
        "ALTER TABLE region_resources ADD COLUMN refreshed_generation INTEGER "
        "NOT NULL DEFAULT 0");
    db->exec(
        "ALTER TABLE region_tiles ADD COLUMN refreshed_generation INTEGER NOT "
        "NULL DEFAULT 0");
    db->exec("PRAGMA user_version = 9");
    transaction.commit();
}

void OfflineDatabase::vacuum() {
    assert(db);
    checkFlags();

    if (getPragma<int64_t>("PRAGMA auto_vacuum") != 2 /*INCREMENTAL*/) {
        db->exec("PRAGMA auto_vacuum = INCREMENTAL");
        db->exec("VACUUM");
    } else {
        db->exec("PRAGMA incremental_vacuum");
    }

    db->exec("PRAGMA wal_checkpoint(TRUNCATE)"); // Does nothing if WAL is not enabled
    db->exec("PRAGMA optimize");
}

void OfflineDatabase::checkFlags() const {
    if (readOnly) {
        throw std::runtime_error("Cannot modify database in read-only mode");
    }
}

mapbox::sqlite::Statement& OfflineDatabase::getStatement(const char* sql) {
    if (!db) {
        initialize();
    }
    auto it = statements.find(sql);
    if (it == statements.end()) {
        it = statements.emplace(sql, std::make_unique<mapbox::sqlite::Statement>(*db, sql)).first;
    }
    return *it->second;
}

std::optional<Response> OfflineDatabase::get(const Resource& resource) try {
    if (disabled()) {
        return std::nullopt;
    }

    auto result = getInternal(resource);
    return result ? std::optional<Response>{result->first} : std::nullopt;
} catch (...) {
    handleError("read resource");
    return std::nullopt;
}

std::optional<std::pair<Response, uint64_t>> OfflineDatabase::getInternal(const Resource& resource) {
    if (resource.kind == Resource::Kind::Tile) {
        assert(resource.tileData);
        return getTile(*resource.tileData);
    } else {
        return getResource(resource);
    }
}

std::optional<int64_t> OfflineDatabase::hasInternal(const Resource& resource) {
    if (resource.kind == Resource::Kind::Tile) {
        assert(resource.tileData);
        return hasTile(*resource.tileData);
    } else {
        return hasResource(resource);
    }
}

std::pair<bool, uint64_t> OfflineDatabase::put(const Resource& resource, const Response& response) try {
    if (readOnly) return {false, 0};

    if (!db) {
        initialize();
    }

    if (disabled()) {
        return {false, 0};
    }

    mapbox::sqlite::Transaction transaction(*db, mapbox::sqlite::Transaction::Immediate);
    auto result = putInternal(resource, response, true);
    transaction.commit();
    return result;
} catch (...) {
    handleError("write resource");
    return {false, 0};
}

std::pair<bool, uint64_t> OfflineDatabase::putInternal(const Resource& resource,
                                                       const Response& response,
                                                       bool evict_) {
    checkFlags();

    if (response.error) {
        return {false, 0};
    }

    std::string compressedData;
    bool compressed = false;
    uint64_t size = 0;

    if (response.data) {
        compressedData = util::compress(*response.data);
        compressed = compressedData.size() < response.data->size();
        size = compressed ? compressedData.size() : response.data->size();
    }

    if (evict_) {
        if (!evict(1, true)) {
            Log::Info(Event::Database, "Unable to make space for entry");
            return {false, 0};
        }
    }

    bool inserted;

    if (resource.kind == Resource::Kind::Tile) {
        assert(resource.tileData);
        inserted = putTile(*resource.tileData,
                           response,
                           compressed      ? compressedData
                           : response.data ? *response.data
                                           : "",
                           compressed);
    } else {
        inserted = putResource(resource,
                               response,
                               compressed      ? compressedData
                               : response.data ? *response.data
                                               : "",
                               compressed);
    }

    if (inserted && currentAmbientCacheSize) {
        *currentAmbientCacheSize += 1;
    }

    return {inserted, size};
}

std::optional<std::pair<Response, uint64_t>> OfflineDatabase::getResource(const Resource& resource) {
    // Update accessed timestamp used for LRU eviction.
    if (!readOnly) {
        try {
            mapbox::sqlite::Query accessedQuery{getStatement("UPDATE resources SET accessed = ?1 WHERE url = ?2")};
            accessedQuery.bind(1, util::now());
            accessedQuery.bind(2, cacheKey(resource));
            accessedQuery.run();
        } catch (const mapbox::sqlite::Exception& ex) {
            if (ex.code == mapbox::sqlite::ResultCode::NotADB || ex.code == mapbox::sqlite::ResultCode::Corrupt) {
                throw;
            }

            // If we don't have any indication that the database is corrupt, continue as usual.
            Log::Warning(
                Event::Database, static_cast<int>(ex.code), std::string("Can't update timestamp: ") + ex.what());
        }
    }

    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        //        0      1            2            3       4      5
        "SELECT etag, expires, must_revalidate, modified, data, compressed "
        "FROM resources "
        "WHERE url = ?") };
    // clang-format on

    query.bind(1, cacheKey(resource));

    if (!query.run()) {
        return std::nullopt;
    }

    Response response;
    uint64_t size = 0;

    response.etag = query.get<std::optional<std::string>>(0);
    response.expires = query.get<std::optional<Timestamp>>(1);
    response.mustRevalidate = query.get<bool>(2);
    response.modified = query.get<std::optional<Timestamp>>(3);

    auto data = query.get<std::optional<std::string>>(4);
    if (!data) {
        response.noContent = true;
    } else if (query.get<bool>(5)) {
        response.data = std::make_shared<std::string>(util::decompress(*data));
        size = data->length();
    } else {
        response.data = std::make_shared<std::string>(*data);
        size = data->length();
    }

    return std::make_pair(response, size);
}

std::optional<int64_t> OfflineDatabase::hasResource(const Resource& resource) {
    mapbox::sqlite::Query query{getStatement("SELECT length(data) FROM resources WHERE url = ?")};
    query.bind(1, cacheKey(resource));
    if (!query.run()) {
        return std::nullopt;
    }

    return query.get<std::optional<int64_t>>(0);
}

bool OfflineDatabase::putResource(const Resource& resource,
                                  const Response& response,
                                  const std::string& data,
                                  bool compressed) {
    checkFlags();

    if (response.notModified) {
        // clang-format off
        mapbox::sqlite::Query notModifiedQuery{ getStatement(
            "UPDATE resources "
            "SET accessed         = ?1, "
            "    expires          = ?2, "
            "    must_revalidate  = ?3 "
            "WHERE url    = ?4 ") };
        // clang-format on

        notModifiedQuery.bind(1, util::now());
        notModifiedQuery.bind(2, response.expires);
        notModifiedQuery.bind(3, response.mustRevalidate);
        notModifiedQuery.bind(4, cacheKey(resource));
        notModifiedQuery.run();
        return false;
    }

    // We can't use REPLACE because it would change the id value.
    // clang-format off
    mapbox::sqlite::Query updateQuery{ getStatement(
        "UPDATE resources "
        "SET kind            = ?1, "
        "    etag            = ?2, "
        "    expires         = ?3, "
        "    must_revalidate = ?4, "
        "    modified        = ?5, "
        "    accessed        = ?6, "
        "    data            = ?7, "
        "    compressed      = ?8 "
        "WHERE url           = ?9 ") };
    // clang-format on

    updateQuery.bind(1, int(resource.kind));
    updateQuery.bind(2, response.etag);
    updateQuery.bind(3, response.expires);
    updateQuery.bind(4, response.mustRevalidate);
    updateQuery.bind(5, response.modified);
    updateQuery.bind(6, util::now());
    updateQuery.bind(9, cacheKey(resource));

    if (response.noContent) {
        updateQuery.bind(7, nullptr);
        updateQuery.bind(8, false);
    } else {
        updateQuery.bindBlob(7, data.data(), data.size(), false);
        updateQuery.bind(8, compressed);
    }

    updateQuery.run();
    if (updateQuery.changes() != 0) {
        return false;
    }

    // clang-format off
    mapbox::sqlite::Query insertQuery{ getStatement(
        "INSERT INTO resources (url, kind, etag, expires, must_revalidate, modified, accessed, data, compressed) "
        "VALUES                (?1,  ?2,   ?3,   ?4,      ?5,              ?6,       ?7,       ?8,   ?9) ") };
    // clang-format on

    insertQuery.bind(1, cacheKey(resource));
    insertQuery.bind(2, int(resource.kind));
    insertQuery.bind(3, response.etag);
    insertQuery.bind(4, response.expires);
    insertQuery.bind(5, response.mustRevalidate);
    insertQuery.bind(6, response.modified);
    insertQuery.bind(7, util::now());

    if (response.noContent) {
        insertQuery.bind(8, nullptr);
        insertQuery.bind(9, false);
    } else {
        insertQuery.bindBlob(8, data.data(), data.size(), false);
        insertQuery.bind(9, compressed);
    }

    insertQuery.run();

    return true;
}

std::optional<std::pair<Response, uint64_t>> OfflineDatabase::getTile(const Resource::TileData& tile) {
    // Update accessed timestamp used for LRU eviction.
    if (!readOnly) {
        try {
            // clang-format off
            mapbox::sqlite::Query accessedQuery{ getStatement(
                "UPDATE tiles "
                "SET accessed       = ?1 "
                "WHERE url_template = ?2 "
                "  AND pixel_ratio  = ?3 "
                "  AND x            = ?4 "
                "  AND y            = ?5 "
                "  AND z            = ?6 ") };
            // clang-format on

            accessedQuery.bind(1, util::now());
            accessedQuery.bind(2, tile.urlTemplate);
            accessedQuery.bind(3, tile.pixelRatio);
            accessedQuery.bind(4, tile.x);
            accessedQuery.bind(5, tile.y);
            accessedQuery.bind(6, tile.z);
            accessedQuery.run();
        } catch (const mapbox::sqlite::Exception& ex) {
            if (ex.code == mapbox::sqlite::ResultCode::NotADB || ex.code == mapbox::sqlite::ResultCode::Corrupt) {
                throw;
            }

            // If we don't have any indication that the database is corrupt, continue as usual.
            Log::Warning(
                Event::Database, static_cast<int>(ex.code), std::string("Can't update timestamp: ") + ex.what());
        }
    }

    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        //        0      1           2,            3,      4,      5
        "SELECT etag, expires, must_revalidate, modified, data, compressed "
        "FROM tiles "
        "WHERE url_template = ?1 "
        "  AND pixel_ratio  = ?2 "
        "  AND x            = ?3 "
        "  AND y            = ?4 "
        "  AND z            = ?5 ") };
    // clang-format on

    query.bind(1, tile.urlTemplate);
    query.bind(2, tile.pixelRatio);
    query.bind(3, tile.x);
    query.bind(4, tile.y);
    query.bind(5, tile.z);

    if (!query.run()) {
        return std::nullopt;
    }

    Response response;
    uint64_t size = 0;

    response.etag = query.get<std::optional<std::string>>(0);
    response.expires = query.get<std::optional<Timestamp>>(1);
    response.mustRevalidate = query.get<bool>(2);
    response.modified = query.get<std::optional<Timestamp>>(3);

    std::optional<std::string> data = query.get<std::optional<std::string>>(4);
    if (!data) {
        response.noContent = true;
    } else if (query.get<bool>(5)) {
        response.data = std::make_shared<std::string>(util::decompress(*data));
        size = data->length();
    } else {
        response.data = std::make_shared<std::string>(*data);
        size = data->length();
    }

    return std::make_pair(response, size);
}

std::optional<int64_t> OfflineDatabase::hasTile(const Resource::TileData& tile) {
    // clang-format off
    mapbox::sqlite::Query size{ getStatement(
        "SELECT length(data) "
        "FROM tiles "
        "WHERE url_template = ?1 "
        "  AND pixel_ratio  = ?2 "
        "  AND x            = ?3 "
        "  AND y            = ?4 "
        "  AND z            = ?5 ") };
    // clang-format on

    size.bind(1, tile.urlTemplate);
    size.bind(2, tile.pixelRatio);
    size.bind(3, tile.x);
    size.bind(4, tile.y);
    size.bind(5, tile.z);

    if (!size.run()) {
        return std::nullopt;
    }

    return size.get<std::optional<int64_t>>(0);
}

bool OfflineDatabase::putTile(const Resource::TileData& tile,
                              const Response& response,
                              const std::string& data,
                              bool compressed) {
    checkFlags();

    if (response.notModified) {
        // clang-format off
        mapbox::sqlite::Query notModifiedQuery{ getStatement(
            "UPDATE tiles "
            "SET accessed        = ?1, "
            "    expires         = ?2, "
            "    must_revalidate = ?3 "
            "WHERE url_template  = ?4 "
            "  AND pixel_ratio   = ?5 "
            "  AND x             = ?6 "
            "  AND y             = ?7 "
            "  AND z             = ?8 ") };
        // clang-format on

        notModifiedQuery.bind(1, util::now());
        notModifiedQuery.bind(2, response.expires);
        notModifiedQuery.bind(3, response.mustRevalidate);
        notModifiedQuery.bind(4, tile.urlTemplate);
        notModifiedQuery.bind(5, tile.pixelRatio);
        notModifiedQuery.bind(6, tile.x);
        notModifiedQuery.bind(7, tile.y);
        notModifiedQuery.bind(8, tile.z);
        notModifiedQuery.run();
        return false;
    }

    // We can't use REPLACE because it would change the id value.

    // clang-format off
    mapbox::sqlite::Query updateQuery{ getStatement(
        "UPDATE tiles "
        "SET modified        = ?1, "
        "    etag            = ?2, "
        "    expires         = ?3, "
        "    must_revalidate = ?4, "
        "    accessed        = ?5, "
        "    data            = ?6, "
        "    compressed      = ?7 "
        "WHERE url_template  = ?8 "
        "  AND pixel_ratio   = ?9 "
        "  AND x             = ?10 "
        "  AND y             = ?11 "
        "  AND z             = ?12 ") };
    // clang-format on

    updateQuery.bind(1, response.modified);
    updateQuery.bind(2, response.etag);
    updateQuery.bind(3, response.expires);
    updateQuery.bind(4, response.mustRevalidate);
    updateQuery.bind(5, util::now());
    updateQuery.bind(8, tile.urlTemplate);
    updateQuery.bind(9, tile.pixelRatio);
    updateQuery.bind(10, tile.x);
    updateQuery.bind(11, tile.y);
    updateQuery.bind(12, tile.z);

    if (response.noContent) {
        updateQuery.bind(6, nullptr);
        updateQuery.bind(7, false);
    } else {
        updateQuery.bindBlob(6, data.data(), data.size(), false);
        updateQuery.bind(7, compressed);
    }

    updateQuery.run();
    if (updateQuery.changes() != 0) {
        return false;
    }

    // clang-format off
    mapbox::sqlite::Query insertQuery{ getStatement(
        "INSERT INTO tiles (url_template, pixel_ratio, x,  y,  z,  modified, must_revalidate, etag, expires, accessed,  data, compressed) "
        "VALUES            (?1,           ?2,          ?3, ?4, ?5, ?6,       ?7,              ?8,   ?9,      ?10,       ?11,  ?12)") };
    // clang-format on

    insertQuery.bind(1, tile.urlTemplate);
    insertQuery.bind(2, tile.pixelRatio);
    insertQuery.bind(3, tile.x);
    insertQuery.bind(4, tile.y);
    insertQuery.bind(5, tile.z);
    insertQuery.bind(6, response.modified);
    insertQuery.bind(7, response.mustRevalidate);
    insertQuery.bind(8, response.etag);
    insertQuery.bind(9, response.expires);
    insertQuery.bind(10, util::now());

    if (response.noContent) {
        insertQuery.bind(11, nullptr);
        insertQuery.bind(12, false);
    } else {
        insertQuery.bindBlob(11, data.data(), data.size(), false);
        insertQuery.bind(12, compressed);
    }

    insertQuery.run();

    return true;
}

std::exception_ptr OfflineDatabase::invalidateAmbientCache() try {
    checkFlags();

    // clang-format off
    mapbox::sqlite::Query tileQuery{ getStatement(
        "UPDATE tiles "
        "SET expires = 0, must_revalidate = 1 "
        "WHERE id NOT IN ("
        "    SELECT tile_id FROM region_tiles"
        ")"
    ) };
    // clang-format on

    tileQuery.run();

    // clang-format off
    mapbox::sqlite::Query resourceQuery{ getStatement(
        "UPDATE resources "
        "SET expires = 0, must_revalidate = 1 "
        "WHERE id NOT IN ("
        "    SELECT resource_id FROM region_resources"
        ")"
    ) };
    // clang-format on

    resourceQuery.run();

    return nullptr;
} catch (...) {
    handleError("invalidate ambient cache");
    return std::current_exception();
}

std::exception_ptr OfflineDatabase::clearAmbientCache() try {
    checkFlags();

    // clang-format off
    mapbox::sqlite::Query tileQuery{ getStatement(
        "DELETE FROM tiles "
        "WHERE id IN ("
        "   SELECT id FROM tiles"
        "   EXCEPT"
        "   SELECT tile_id FROM region_tiles"
        ")"
    ) };
    // clang-format on

    tileQuery.run();

    // clang-format off
    mapbox::sqlite::Query resourceQuery{ getStatement(
        "DELETE FROM resources "
        "WHERE id IN ("
        "   SELECT id FROM resources"
        "   EXCEPT"
        "   SELECT resource_id FROM region_resources"
        ")"
    ) };
    // clang-format on

    resourceQuery.run();

    currentAmbientCacheSize.reset();

    if (autopack) vacuum();

    return nullptr;
} catch (...) {
    handleError("clear ambient cache");
    return std::current_exception();
}

std::exception_ptr OfflineDatabase::invalidateRegion(int64_t regionID) try {
    checkFlags();

    {
        // clang-format off
        mapbox::sqlite::Query tileQuery{ getStatement(
            "UPDATE tiles "
            "SET expires = 0, must_revalidate = 1 "
            "WHERE id IN ("
            "    SELECT tile_id FROM region_tiles WHERE region_id = ?"
            ")"
        ) };
        // clang-format on

        tileQuery.bind(1, regionID);
        tileQuery.run();

        // clang-format off
        mapbox::sqlite::Query resourceQuery{ getStatement(
            "UPDATE resources "
            "SET expires = 0, must_revalidate = 1 "
            "WHERE id IN ("
            "    SELECT resource_id FROM region_resources WHERE region_id = ?"
            ")"
        ) };
        // clang-format on

        resourceQuery.bind(1, regionID);
        resourceQuery.run();
    }

    assert(db);
    return nullptr;
} catch (...) {
    handleError("invalidate region");
    return std::current_exception();
}

std::exception_ptr OfflineDatabase::refreshRegion(int64_t regionID,
                                                  const OfflineRegionDefinition& definition) try {
    checkFlags();

    const auto now = util::now();
    int64_t refreshGeneration = 0;
    Timestamp generationAt = now;
    {
        // clang-format off
        mapbox::sqlite::Query query{ getStatement(
            "SELECT refresh, refresh_generation, refresh_generation_at, pending_definition, definition "
            "FROM regions "
            "WHERE id = ?1 "
        ) };
        // clang-format on
        query.bind(1, regionID);
        if (query.run()) {
            const bool refreshing = query.get<int64_t>(0) != 0;
            refreshGeneration = query.get<int64_t>(1);
            generationAt = query.get<Timestamp>(2);
            const auto pendingDefinition = query.get<std::optional<std::string>>(3);
            const auto liveDefinition = query.get<std::string>(4);

            bool sameDefinition = false;
            try {
                // While a refresh is in progress, its target lives in the pending definition.
                // A refresh marker from an older schema has only the live definition; treat that
                // as the target so resuming it still keeps the generation.
                const auto previous = decodeOfflineRegionDefinition(
                    (refreshing && pendingDefinition && !pendingDefinition->empty()) ? *pendingDefinition
                                                                                     : liveDefinition);
                sameDefinition = encodeOfflineRegionDefinition(previous) == encodeOfflineRegionDefinition(definition);
            } catch (...) {
                // A malformed stored definition is replaced by the refresh, which counts as a new run.
            }

            const bool generationExpired = generationAt.time_since_epoch().count() <= 0
                                           || now - generationAt >= kRefreshGenerationLifetime;

            // Resuming keeps the generation so the resources fetched by the interrupted run are
            // skipped; a new refresh, one with a changed definition, or one resumed after the
            // generation expired starts the next generation.
            if (!refreshing || !sameDefinition || generationExpired) {
                ++refreshGeneration;
                generationAt = now;
            }
        }
    }

    mapbox::sqlite::Transaction transaction(*db);
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "UPDATE regions "
        "SET pending_definition = ?1, refresh = 1, refresh_generation = ?3, refresh_generation_at = ?4 "
        "WHERE id = ?2 "
    ) };
    // clang-format on
    query.bind(1, encodeOfflineRegionDefinition(definition));
    query.bind(2, regionID);
    query.bind(3, refreshGeneration);
    query.bind(4, generationAt);
    query.run();
    transaction.commit();

    return nullptr;
} catch (...) {
    handleError("refresh region");
    return std::current_exception();
}

bool OfflineDatabase::getRegionRefresh(int64_t regionID) try {
    mapbox::sqlite::Query query{getStatement("SELECT refresh FROM regions WHERE id = ?1")};
    query.bind(1, regionID);
    if (!query.run()) {
        return false;
    }

    return query.get<int64_t>(0) != 0;
} catch (...) {
    handleError("read region refresh");
    return false;
}

std::exception_ptr OfflineDatabase::clearRegionRefresh(int64_t regionID) try {
    checkFlags();

    mapbox::sqlite::Transaction transaction(*db);
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "UPDATE regions "
        "SET definition = COALESCE(pending_definition, definition), "
        "    pending_definition = NULL, "
        "    refresh = 0 "
        "WHERE id = ?1"
    ) };
    // clang-format on
    query.bind(1, regionID);
    query.run();
    transaction.commit();

    return nullptr;
} catch (...) {
    handleError("clear region refresh");
    return std::current_exception();
}

int64_t OfflineDatabase::getRegionRefreshGeneration(int64_t regionID) try {
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "SELECT CASE WHEN refresh != 0 THEN refresh_generation ELSE 0 END "
        "FROM regions "
        "WHERE id = ?1 "
    ) };
    // clang-format on
    query.bind(1, regionID);
    if (!query.run()) {
        return 0;
    }

    return query.get<int64_t>(0);
} catch (...) {
    handleError("read region refresh generation");
    return 0;
}

bool OfflineDatabase::isRegionResourceRefreshed(int64_t regionID,
                                                const Resource& resource,
                                                int64_t refreshGeneration) try {
    if (refreshGeneration <= 0) {
        return false;
    }

    if (resource.kind == Resource::Kind::Tile) {
        const Resource::TileData& tile = *resource.tileData;

        // clang-format off
        mapbox::sqlite::Query query{ getStatement(
            "SELECT 1 "
            "FROM region_tiles "
            "WHERE region_id            = ?1 "
            "  AND refreshed_generation = ?2 "
            "  AND tile_id = ("
            "    SELECT id FROM tiles "
            "    WHERE url_template = ?3 "
            "      AND pixel_ratio  = ?4 "
            "      AND x            = ?5 "
            "      AND y            = ?6 "
            "      AND z            = ?7) "
        ) };
        // clang-format on

        query.bind(1, regionID);
        query.bind(2, refreshGeneration);
        query.bind(3, tile.urlTemplate);
        query.bind(4, tile.pixelRatio);
        query.bind(5, tile.x);
        query.bind(6, tile.y);
        query.bind(7, tile.z);
        return query.run();
    }

    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "SELECT 1 "
        "FROM region_resources "
        "WHERE region_id            = ?1 "
        "  AND refreshed_generation = ?2 "
        "  AND resource_id = ("
        "    SELECT id FROM resources WHERE url = ?3) "
    ) };
    // clang-format on

    query.bind(1, regionID);
    query.bind(2, refreshGeneration);
    query.bind(3, cacheKey(resource));
    return query.run();
} catch (...) {
    handleError("read region resource refresh generation");
    return false;
}

int64_t OfflineDatabase::bumpRegionRefreshGeneration(int64_t regionID) try {
    checkFlags();

    mapbox::sqlite::Transaction transaction(*db);
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "UPDATE regions "
        "SET refresh_generation = refresh_generation + 1, refresh_generation_at = ?2 "
        "WHERE id = ?1 AND refresh != 0 "
    ) };
    // clang-format on
    query.bind(1, regionID);
    query.bind(2, util::now());
    query.run();
    transaction.commit();

    return getRegionRefreshGeneration(regionID);
} catch (...) {
    handleError("bump region refresh generation");
    return 0;
}

int64_t OfflineDatabase::acquireRegionRefreshGeneration(int64_t regionID) try {
    checkFlags();

    int64_t refreshGeneration = 0;
    Timestamp generationAt;
    {
        // clang-format off
        mapbox::sqlite::Query query{ getStatement(
            "SELECT refresh, refresh_generation, refresh_generation_at "
            "FROM regions "
            "WHERE id = ?1 "
        ) };
        // clang-format on
        query.bind(1, regionID);
        if (!query.run() || query.get<int64_t>(0) == 0) {
            return 0;
        }

        refreshGeneration = query.get<int64_t>(1);
        generationAt = query.get<Timestamp>(2);
    }

    const bool generationExpired = refreshGeneration <= 0
                                   || generationAt.time_since_epoch().count() <= 0
                                   || util::now() - generationAt >= kRefreshGenerationLifetime;
    if (!generationExpired) {
        return refreshGeneration;
    }

    mapbox::sqlite::Transaction transaction(*db);
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "UPDATE regions "
        "SET refresh_generation = ?1, refresh_generation_at = ?2 "
        "WHERE id = ?3 AND refresh != 0 "
    ) };
    // clang-format on
    query.bind(1, refreshGeneration + 1);
    query.bind(2, util::now());
    query.bind(3, regionID);
    query.run();
    transaction.commit();

    return refreshGeneration + 1;
} catch (...) {
    handleError("acquire region refresh generation");
    return 0;
}

expected<OfflineRegions, std::exception_ptr> OfflineDatabase::listRegions() try {
    mapbox::sqlite::Query query{getStatement("SELECT id, definition, description FROM regions")};
    OfflineRegions result;
    while (query.run()) {
        const auto id = query.get<int64_t>(0);
        const auto definition = query.get<std::string>(1);
        const auto description = query.get<std::vector<uint8_t>>(2);
        try {
            // Construct, then move because this constructor is private.
            OfflineRegion region(id, decodeOfflineRegionDefinition(definition), description);
            result.emplace_back(std::move(region));
        } catch (const std::exception& ex) {
            // Catch errors from malformed offline region definitions
            // and skip them.
            Log::Error(Event::General, ex.what());
        }
    }
    // Explicit move to avoid triggering the copy constructor.
    return {std::move(result)};
} catch (...) {
    handleError("list regions");
    return unexpected<std::exception_ptr>(std::current_exception());
}

expected<std::optional<OfflineRegion>, std::exception_ptr> OfflineDatabase::getRegion(const int64_t regionID) try {
    mapbox::sqlite::Query query{getStatement("SELECT definition, description FROM regions WHERE id = ?1")};
    query.bind(1, regionID);
    if (query.run()) {
        const auto definition = query.get<std::string>(0);
        const auto description = query.get<std::vector<uint8_t>>(1);

        if (definition.empty() && description.empty()) {
            throw std::runtime_error("Region " + std::to_string(regionID) + " not found in database");
        }

        OfflineRegion result(regionID, decodeOfflineRegionDefinition(definition), description);
        return {std::move(result)};
    }
    return std::nullopt;
} catch (...) {
    handleError("get region");
    return unexpected<std::exception_ptr>(std::current_exception());
}

expected<OfflineRegion, std::exception_ptr> OfflineDatabase::createRegion(const OfflineRegionDefinition& definition,
                                                                          const OfflineRegionMetadata& metadata) try {
    checkFlags();

    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "INSERT INTO regions (definition, description) "
        "VALUES              (?1,         ?2) ") };
    // clang-format on

    query.bind(1, encodeOfflineRegionDefinition(definition));
    query.bindBlob(2, metadata);
    query.run();
    return OfflineRegion(query.lastInsertRowId(), definition, metadata);
} catch (...) {
    handleError("create region");
    return unexpected<std::exception_ptr>(std::current_exception());
}

expected<OfflineRegions, std::exception_ptr> OfflineDatabase::mergeDatabase(const std::string& sideDatabasePath) {
    checkFlags();

    try {
        // clang-format off
        mapbox::sqlite::Query query{ getStatement("ATTACH DATABASE ?1 AS side") };
        // clang-format on

        query.bind(1, sideDatabasePath);
        query.run();
    } catch (const mapbox::sqlite::Exception& ex) {
        Log::Error(Event::Database,
                   static_cast<int>(ex.code),
                   std::string("Can't attach database (") + sideDatabasePath + ") for merge: " + ex.what());

        return unexpected<std::exception_ptr>(std::current_exception());
    }
    try {
        // Side databases from version 6 carry every column this merge copies; the columns added
        // later are left at their defaults. A side database from a newer version is refused.
        auto sideUserVersion = static_cast<int>(getPragma<int64_t>("PRAGMA side.user_version"));
        const auto mainUserVersion = getPragma<int64_t>("PRAGMA user_version");
        if (sideUserVersion < 6 || sideUserVersion > mainUserVersion) {
            throw std::runtime_error("Merge database has incorrect user_version");
        }

        mapbox::sqlite::Transaction transaction(*db);
        db->exec(mergeSideloadedDatabaseSQL);
        transaction.commit();

        // clang-format off
        mapbox::sqlite::Query queryRegions{ getStatement(
            "SELECT DISTINCT r.id, r.definition, r.description "
            "FROM side.regions sr "
            "JOIN regions r ON sr.definition = r.definition  AND sr.description IS r.description") };
        // clang-format on

        OfflineRegions result;
        while (queryRegions.run()) {
            // Construct, then move because this constructor is private.
            OfflineRegion region(queryRegions.get<int64_t>(0),
                                 decodeOfflineRegionDefinition(queryRegions.get<std::string>(1)),
                                 queryRegions.get<std::vector<uint8_t>>(2));
            result.emplace_back(std::move(region));
        }
        db->exec("DETACH DATABASE side");
        // Explicit move to avoid triggering the copy constructor.
        return {std::move(result)};
    } catch (const std::runtime_error& ex) {
        db->exec("DETACH DATABASE side");
        Log::Error(Event::Database, std::string(ex.what()));

        return unexpected<std::exception_ptr>(std::current_exception());
    }
    return {};
}

expected<OfflineRegions, std::exception_ptr>
OfflineDatabase::mergeTilepack(const std::string& sideDatabasePath, const int64_t regionID) {
    checkFlags();

    try {
        // clang-format off
        mapbox::sqlite::Query query{ getStatement("ATTACH DATABASE ?1 AS side") };
        // clang-format on

        query.bind(1, sideDatabasePath);
        query.run();
    } catch (const mapbox::sqlite::Exception& ex) {
        Log::Error(Event::Database, static_cast<int>(ex.code), "Can't attach database (" + sideDatabasePath + ") for merge: " + ex.what());
        return unexpected<std::exception_ptr>(std::current_exception());
    }

    // Tilepacks always have one region containing all resources/tiles.
    try {
        // clang-format off
        mapbox::sqlite::Query query{ getStatement(
            "CREATE TEMPORARY TABLE region_mapping AS "
            "  SELECT 1 AS side_region_id, ?1 AS main_region_id"
        )};
        // clang-format on

        query.bind(1, regionID);
        query.run();
    } catch (const mapbox::sqlite::Exception& ex) {
        Log::Error(Event::Database, static_cast<int>(ex.code), std::string("Can't create a necessary temp table for merge: ") + ex.what());
        return unexpected<std::exception_ptr>(std::current_exception());
    }

    try {
        // Side databases from version 6 carry every column this merge copies; the columns added
        // later are left at their defaults. A side database from a newer version is refused.
        auto sideUserVersion = static_cast<int>(getPragma<int64_t>("PRAGMA side.user_version"));
        const auto mainUserVersion = getPragma<int64_t>("PRAGMA user_version");
        if (sideUserVersion < 6 || sideUserVersion > mainUserVersion) {
            throw std::runtime_error("Tilepack has incorrect user_version");
        }

        mapbox::sqlite::Transaction transaction(*db);
        db->exec(mergeTilepackDatabaseSQL);
        transaction.commit();

        // clang-format off
        mapbox::sqlite::Query queryRegions{ getStatement(
            "SELECT DISTINCT r.id, r.definition, r.description "
            "FROM side.regions sr "
            "JOIN regions r ON sr.definition = r.definition  AND sr.description IS r.description"
        )};
        // clang-format on

        OfflineRegions result;
        while (queryRegions.run()) {
            // Construct, then move because this constructor is private.
            OfflineRegion region(queryRegions.get<int64_t>(0),
                                 decodeOfflineRegionDefinition(queryRegions.get<std::string>(1)),
                                 queryRegions.get<std::vector<uint8_t>>(2));
            result.emplace_back(std::move(region));
        }

        db->exec("DETACH DATABASE side");
        // Explicit move to avoid triggering the copy constructor.
        return { std::move(result) };
    } catch (const std::runtime_error& ex) {
        db->exec("DETACH DATABASE side");
        Log::Error(Event::Database, ex.what());

        return unexpected<std::exception_ptr>(std::current_exception());
    }

    return {};
}

expected<OfflineRegionMetadata, std::exception_ptr> OfflineDatabase::updateMetadata(
    const int64_t regionID, const OfflineRegionMetadata& metadata) try {
    checkFlags();

    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
                                  "UPDATE regions SET description = ?1 "
                                  "WHERE id = ?2") };
    // clang-format on
    query.bindBlob(1, metadata);
    query.bind(2, regionID);
    query.run();

    return metadata;
} catch (...) {
    handleError("update region metadata");
    return unexpected<std::exception_ptr>(std::current_exception());
}

std::exception_ptr OfflineDatabase::deleteRegion(OfflineRegion&& region) try {
    checkFlags();

    {
        mapbox::sqlite::Query query{getStatement("DELETE FROM regions WHERE id = ?")};
        query.bind(1, region.getID());
        query.run();
    }

    currentAmbientCacheSize.reset();
    evict(0, true);

    assert(db);
    if (autopack) vacuum();

    return nullptr;
} catch (...) {
    handleError("delete region");
    return std::current_exception();
}

std::optional<std::pair<Response, uint64_t>> OfflineDatabase::getRegionResource(const Resource& resource) try {
    return getInternal(resource);
} catch (...) {
    handleError("read region resource");
    return std::nullopt;
}

std::optional<int64_t> OfflineDatabase::hasRegionResource(const Resource& resource) try {
    return hasInternal(resource);
} catch (...) {
    handleError("query region resource");
    return std::nullopt;
}

uint64_t OfflineDatabase::putRegionResource(int64_t regionID, const Resource& resource, const Response& response) try {
    checkFlags();

    if (!db) {
        initialize();
    }
    mapbox::sqlite::Transaction transaction(*db);
    auto size = putRegionResourceInternal(regionID, resource, response, getRegionRefreshGeneration(regionID));
    transaction.commit();
    return size;
} catch (...) {
    handleError("write region resource");
    return 0;
}

void OfflineDatabase::putRegionResources(int64_t regionID,
                                         const std::list<std::tuple<Resource, Response>>& resources,
                                         OfflineRegionStatus& status) try {
    checkFlags();

    if (!db) {
        initialize();
    }
    mapbox::sqlite::Transaction transaction(*db);

    // Accumulate all statistics locally first before adding them to the
    // OfflineRegionStatus object to ensure correctness when the transaction
    // fails.
    uint64_t completedResourceCount = 0;
    uint64_t completedResourceSize = 0;
    uint64_t completedTileCount = 0;
    uint64_t completedTileSize = 0;

    const auto refreshGeneration = getRegionRefreshGeneration(regionID);
    for (const auto& elem : resources) {
        const auto& resource = std::get<0>(elem);
        const auto& response = std::get<1>(elem);

        uint64_t resourceSize = putRegionResourceInternal(regionID, resource, response, refreshGeneration);
        completedResourceCount++;
        completedResourceSize += resourceSize;
        if (resource.kind == Resource::Kind::Tile) {
            completedTileCount += 1;
            completedTileSize += resourceSize;
        }
    }

    // Commit the completed batch
    transaction.commit();

    status.completedResourceCount += completedResourceCount;
    status.completedResourceSize += completedResourceSize;
    status.completedTileCount += completedTileCount;
    status.completedTileSize += completedTileSize;
} catch (...) {
    handleError("write region resources");
}

uint64_t OfflineDatabase::putRegionResourceInternal(int64_t regionID,
                                                    const Resource& resource,
                                                    const Response& response,
                                                    int64_t refreshGeneration) {
    checkFlags();

    uint64_t size = putInternal(resource, response, false).second;
    markUsed(regionID, resource, refreshGeneration);

    return size;
}

bool OfflineDatabase::markUsed(int64_t regionID, const Resource& resource, int64_t refreshGeneration) {
    checkFlags();

    if (resource.kind == Resource::Kind::Tile) {
        // clang-format off
        mapbox::sqlite::Query insertQuery{ getStatement(
            "INSERT OR IGNORE INTO region_tiles (region_id, tile_id) "
            "SELECT                              ?1,        tiles.id "
            "FROM tiles "
            "WHERE url_template = ?2 "
            "  AND pixel_ratio  = ?3 "
            "  AND x            = ?4 "
            "  AND y            = ?5 "
            "  AND z            = ?6 ") };
        // clang-format on

        const Resource::TileData& tile = *resource.tileData;
        insertQuery.bind(1, regionID);
        insertQuery.bind(2, tile.urlTemplate);
        insertQuery.bind(3, tile.pixelRatio);
        insertQuery.bind(4, tile.x);
        insertQuery.bind(5, tile.y);
        insertQuery.bind(6, tile.z);
        insertQuery.run();

        bool notOnThisRegion = insertQuery.changes() != 0;

        if (refreshGeneration > 0) {
            // The usage row already exists during a resume; record that this run fetched the tile.
            // clang-format off
            mapbox::sqlite::Query updateQuery{ getStatement(
                "UPDATE region_tiles "
                "SET refreshed_generation = ?1 "
                "WHERE region_id = ?2 "
                "  AND tile_id IN ("
                "    SELECT id FROM tiles "
                "    WHERE url_template = ?3 "
                "      AND pixel_ratio  = ?4 "
                "      AND x            = ?5 "
                "      AND y            = ?6 "
                "      AND z            = ?7)") };
            // clang-format on
            updateQuery.bind(1, refreshGeneration);
            updateQuery.bind(2, regionID);
            updateQuery.bind(3, tile.urlTemplate);
            updateQuery.bind(4, tile.pixelRatio);
            updateQuery.bind(5, tile.x);
            updateQuery.bind(6, tile.y);
            updateQuery.bind(7, tile.z);
            updateQuery.run();
        }

        // clang-format off
        mapbox::sqlite::Query selectQuery{ getStatement(
            "SELECT region_id "
            "FROM region_tiles, tiles "
            "WHERE region_id   != ?1 "
            "  AND tile_id      = id "
            "  AND url_template = ?2 "
            "  AND pixel_ratio  = ?3 "
            "  AND x            = ?4 "
            "  AND y            = ?5 "
            "  AND z            = ?6 "
            "LIMIT 1 ") };
        // clang-format on

        selectQuery.bind(1, regionID);
        selectQuery.bind(2, tile.urlTemplate);
        selectQuery.bind(3, tile.pixelRatio);
        selectQuery.bind(4, tile.x);
        selectQuery.bind(5, tile.y);
        selectQuery.bind(6, tile.z);

        bool notOnOtherRegion = !selectQuery.run();

        return notOnThisRegion && notOnOtherRegion;
    } else {
        // clang-format off
        mapbox::sqlite::Query insertQuery{ getStatement(
            "INSERT OR IGNORE INTO region_resources (region_id, resource_id) "
            "SELECT                                  ?1,        resources.id "
            "FROM resources "
            "WHERE resources.url = ?2 ") };
        // clang-format on

        insertQuery.bind(1, regionID);
        insertQuery.bind(2, cacheKey(resource));
        insertQuery.run();

        bool notOnThisRegion = insertQuery.changes() != 0;

        if (refreshGeneration > 0) {
            // clang-format off
            mapbox::sqlite::Query updateQuery{ getStatement(
                "UPDATE region_resources "
                "SET refreshed_generation = ?1 "
                "WHERE region_id = ?2 "
                "  AND resource_id IN ("
                "    SELECT id FROM resources WHERE url = ?3)") };
            // clang-format on
            updateQuery.bind(1, refreshGeneration);
            updateQuery.bind(2, regionID);
            updateQuery.bind(3, cacheKey(resource));
            updateQuery.run();
        }

        if (!notOnThisRegion) {
            return false;
        }

        // clang-format off
        mapbox::sqlite::Query selectQuery{ getStatement(
            "SELECT region_id "
            "FROM region_resources, resources "
            "WHERE region_id    !=  ?1 "
            "  AND resources.url = ?2 "
            "LIMIT 1 ") };
        // clang-format on

        selectQuery.bind(1, regionID);
        selectQuery.bind(2, cacheKey(resource));
        return !selectQuery.run();
    }
}

expected<OfflineRegionDefinition, std::exception_ptr> OfflineDatabase::getRegionDefinition(int64_t regionID) try {
    mapbox::sqlite::Query query{getStatement("SELECT definition FROM regions WHERE id = ?1")};
    query.bind(1, regionID);
    query.run();

    return decodeOfflineRegionDefinition(query.get<std::string>(0));
} catch (...) {
    handleError("load region");
    return unexpected<std::exception_ptr>(std::current_exception());
}

expected<OfflineRegionDefinition, std::exception_ptr> OfflineDatabase::getRegionDownloadDefinition(
    int64_t regionID) try {
    // clang-format off
    mapbox::sqlite::Query query{getStatement(
        "SELECT CASE WHEN refresh != 0 AND pending_definition IS NOT NULL "
        "            THEN pending_definition ELSE definition END "
        "FROM regions WHERE id = ?1"
    )};
    // clang-format on
    query.bind(1, regionID);
    query.run();

    return decodeOfflineRegionDefinition(query.get<std::string>(0));
} catch (...) {
    handleError("load region download definition");
    return unexpected<std::exception_ptr>(std::current_exception());
}

expected<OfflineRegionStatus, std::exception_ptr> OfflineDatabase::getRegionCompletedStatus(int64_t regionID) try {
    OfflineRegionStatus result;

    std::tie(result.completedResourceCount, result.completedResourceSize) = getCompletedResourceCountAndSize(regionID);
    std::tie(result.completedTileCount, result.completedTileSize) = getCompletedTileCountAndSize(regionID);

    result.completedResourceCount += result.completedTileCount;
    result.completedResourceSize += result.completedTileSize;

    return result;
} catch (...) {
    handleError("get region status");
    return unexpected<std::exception_ptr>(std::current_exception());
}

std::pair<int64_t, int64_t> OfflineDatabase::getCompletedResourceCountAndSize(int64_t regionID) {
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "SELECT COUNT(*), SUM(LENGTH(data)) "
        "FROM region_resources, resources "
        "WHERE region_id = ?1 "
        "AND resource_id = resources.id ") };
    // clang-format on
    query.bind(1, regionID);
    query.run();
    return {query.get<int64_t>(0), query.get<int64_t>(1)};
}

std::pair<int64_t, int64_t> OfflineDatabase::getCompletedTileCountAndSize(int64_t regionID) {
    // clang-format off
    mapbox::sqlite::Query query{ getStatement(
        "SELECT COUNT(*), SUM(LENGTH(data)) "
        "FROM region_tiles, tiles "
        "WHERE region_id = ?1 "
        "AND tile_id = tiles.id ") };
    // clang-format on
    query.bind(1, regionID);
    query.run();
    return {query.get<int64_t>(0), query.get<int64_t>(1)};
}

template <class T>
T OfflineDatabase::getPragma(const char* sql) {
    mapbox::sqlite::Query query{getStatement(sql)};
    query.run();
    return query.get<T>(0);
}

// Remove least-recently used resources and tiles until the used size is
// less than the maximum cache size. Returns false if this condition cannot be
// satisfied.
bool OfflineDatabase::evict(uint64_t neededFreeSize, bool limitNumberOfResourcesToDelete) {
    checkFlags();
    uint64_t ambientCacheSize = (initAmbientCacheSize() == nullptr) ? *currentAmbientCacheSize
                                                                    : maximumAmbientCacheSize;
    uint64_t newAmbientCacheSize = ambientCacheSize + neededFreeSize;

    if (newAmbientCacheSize > maximumAmbientCacheSize) {
        uint64_t resourcesToDelete = (newAmbientCacheSize - maximumAmbientCacheSize) + 100;
        if (limitNumberOfResourcesToDelete) {
            // Don't delete more than 200 elements to prevent hangs
            resourcesToDelete = std::min(uint64_t(200), resourcesToDelete);
        }
        Log::Debug(Event::Database, "evict ambient cache, new = " + std::to_string(newAmbientCacheSize) + ", maximum = " + std::to_string(maximumAmbientCacheSize) + ", removing " + std::to_string(resourcesToDelete));

        // clang-format off
        mapbox::sqlite::Query accessedQuery{ getStatement(
            "SELECT max(accessed) "
            "FROM ( "
            "    SELECT accessed "
            "    FROM resources "
            "    LEFT JOIN region_resources "
            "    ON resource_id = resources.id "
            "    WHERE resource_id IS NULL "
            "  UNION ALL "
            "    SELECT accessed "
            "    FROM tiles "
            "    LEFT JOIN region_tiles "
            "    ON tile_id = tiles.id "
            "    WHERE tile_id IS NULL "
            "  ORDER BY accessed ASC LIMIT ?1 "
            ") "
        ) };
        accessedQuery.bind(1, int(resourcesToDelete));
        // clang-format on
        if (!accessedQuery.run()) {
            return false;
        }
        Timestamp accessed = accessedQuery.get<Timestamp>(0);

        // clang-format off
        mapbox::sqlite::Query resourceQuery{ getStatement(
            "DELETE FROM resources "
            "WHERE id IN ( "
            "  SELECT id FROM resources "
            "  LEFT JOIN region_resources "
            "  ON resource_id = resources.id "
            "  WHERE resource_id IS NULL "
            "  AND accessed <= ?1 "
            ") ") };
        // clang-format on
        resourceQuery.bind(1, accessed);
        resourceQuery.run();
        const uint64_t resourceChanges = resourceQuery.changes();

        // clang-format off
        mapbox::sqlite::Query tileQuery{ getStatement(
            "DELETE FROM tiles "
            "WHERE id IN ( "
            "  SELECT id FROM tiles "
            "  LEFT JOIN region_tiles "
            "  ON tile_id = tiles.id "
            "  WHERE tile_id IS NULL "
            "  AND accessed <= ?1 "
            ") ") };
        // clang-format on
        tileQuery.bind(1, accessed);
        tileQuery.run();
        const uint64_t tileChanges = tileQuery.changes();

        Log::Debug(Event::Database, "evict ambient cache, removed " + std::to_string(resourceChanges) + " resources, " + std::to_string(tileChanges) + " tiles");

        // The cached value of offlineTileCount does not need to be updated
        // here because only non-offline tiles can be removed by eviction.
        if (resourceChanges == 0 && tileChanges == 0) {
            return false;
        }

        currentAmbientCacheSize.reset();
    }

    return true;
}

std::exception_ptr OfflineDatabase::initAmbientCacheSize() {
    if (!currentAmbientCacheSize) {
        try {
            // clang-format off
            mapbox::sqlite::Query query{ getStatement(
            "SELECT SUM(count) "
            "FROM ( "
            "    SELECT count(*) AS count "
            "    FROM tiles "
            "    LEFT JOIN region_tiles "
            "    ON tile_id = tiles.id "
            "    WHERE tile_id IS NULL "
            "  UNION ALL "
            "    SELECT count(*) AS count "
            "    FROM resources "
            "    LEFT JOIN region_resources "
            "    ON resource_id = resources.id "
            "    WHERE resource_id IS NULL "
            ") ") };
            // clang-format on
            query.run();
            currentAmbientCacheSize = query.get<int64_t>(0);
        } catch (const mapbox::sqlite::Exception& ex) {
            handleError(ex, "cannot get current ambient cache size");
            return std::current_exception();
        }
    }

    return nullptr;
}

std::exception_ptr OfflineDatabase::setMaximumAmbientCacheSize(uint64_t size) {
    uint64_t previousMaximumAmbientCacheSize = maximumAmbientCacheSize;

    if (auto exception = initAmbientCacheSize()) {
        return exception;
    }

    try {
        maximumAmbientCacheSize = size;

        if (*currentAmbientCacheSize > maximumAmbientCacheSize) {
            evict(0, false);
            if (autopack) vacuum();
        }

        return nullptr;
    } catch (...) {
        maximumAmbientCacheSize = previousMaximumAmbientCacheSize;
        handleError("set maximum ambient cache size");
        return std::current_exception();
    }
}

void OfflineDatabase::markUsedResources(int64_t regionID, const std::list<Resource>& resources) try {
    if (!db) {
        initialize();
    }
    const auto refreshGeneration = getRegionRefreshGeneration(regionID);
    mapbox::sqlite::Transaction transaction(*db);
    for (const auto& resource : resources) {
        markUsed(regionID, resource, refreshGeneration);
    }
    transaction.commit();
} catch (...) {
    handleError("mark resources as used");
}

std::exception_ptr OfflineDatabase::pack() try {
    if (!db) initialize();
    vacuum();
    return nullptr;
} catch (...) {
    handleError("pack storage");
    return std::current_exception();
}

std::exception_ptr OfflineDatabase::resetDatabase() try {
    removeExisting();
    initialize();
    return nullptr;
} catch (...) {
    handleError("reset database");
    return std::current_exception();
}

void OfflineDatabase::reopenDatabaseReadOnly(bool readOnly_) {
    if (readOnly == readOnly_) return;
    try {
        cleanup();
        readOnly = readOnly_;
        initialize();
    } catch (...) {
        handleError("reopen database read-only");
    }
}

} // namespace mln
