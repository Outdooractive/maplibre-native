#pragma once

#include <mln/storage/file_source.hpp>
#include <mln/storage/offline.hpp>
#include <mln/storage/resource.hpp>

#include <list>
#include <unordered_set>
#include <memory>
#include <deque>

namespace mln {

class OfflineDatabase;
class FileSource;
class AsyncRequest;
class Response;
class Tileset;

namespace style {
class Parser;
} // namespace style

/**
 * Coordinates the request and storage of all resources for an offline region.

 * @private
 */
class OfflineDownload {
public:
    OfflineDownload(int64_t id, OfflineRegionDefinition, OfflineDatabase& offline, FileSource& online);
    ~OfflineDownload();

    void setObserver(std::unique_ptr<OfflineRegionObserver>);
    void setState(OfflineRegionDownloadState);

    /// Re-targets an inactive download for a refresh, keeping its observer. Used when a refresh
    /// is requested for a region whose download is cached in memory.
    void resetForRefresh(OfflineRegionDefinition);

    OfflineRegionStatus getStatus() const;

private:
    void activateDownload();
    void continueDownload();
    void deactivateDownload();
    bool flushResourcesBuffer();

    /*
     * Ensure that the resource is stored in the database, requesting it if necessary.
     * While the request is in progress, it is recorded in `requests`. If the download
     * is deactivated, all in progress requests are cancelled.
     */
    void ensureResource(Resource&&, std::function<void(Response)> = {});

    int64_t id;
    OfflineRegionDefinition definition;
    OfflineDatabase& offlineDatabase;
    FileSource& onlineFileSource;
    OfflineRegionStatus status;
    std::unique_ptr<OfflineRegionObserver> observer;

    /// Whether this download is refreshing the region: stored resources are fetched again and
    /// overwritten in place instead of being skipped.
    bool refreshing = false;

    /// The generation of the running refresh. Resources fetched by it before an interruption are
    /// not fetched again when the refresh resumes.
    int64_t refreshGeneration = 0;

    std::list<std::unique_ptr<AsyncRequest>> requests;
    std::set<std::string> requiredSourceURLs;
    std::deque<Resource> resourcesRemaining;
    std::list<Resource> resourcesToBeMarkedAsUsed;
    std::list<std::tuple<Resource, Response>> buffer;

    void queueResource(Resource&&);
    void queueTiles(style::SourceType, uint16_t tileSize, const Tileset&);
    void markPendingUsedResources();
};

} // namespace mln
