#include "tcApp.h"
#include "pipeline/ObsidianImporter.h"
#include <algorithm>

void tcApp::setup() {
    // 0. Ensure OS bootstrap directory exists
    AppPaths::ensureAppConfigDir();

    // 1. Determine catalog path
    // Priority: --catalog arg > bootstrap lastCatalogPath > GUI dialog
    bootstrap_.load(AppPaths::appConfigPath());

    if (!AppConfig::catalogDir.empty()) {
        catalogPath_ = AppConfig::catalogDir;
    } else if (!AppConfig::chooseCatalog &&
               !bootstrap_.lastCatalogPath.empty() &&
               fs::exists(bootstrap_.lastCatalogPath)) {
        catalogPath_ = bootstrap_.lastCatalogPath;
    } else if (AppConfig::serverMode) {
        string home = getenv("HOME") ? getenv("HOME") : ".";
        catalogPath_ = home + "/Pictures/TrussPhoto";
    } else {
        auto result = loadDialog(
            "Select Catalog Folder",
            "Choose where to store your TrussPhoto catalog",
            "", true);

        if (result.success) {
            catalogPath_ = result.filePath;
        } else {
            string home = getenv("HOME") ? getenv("HOME") : ".";
            catalogPath_ = home + "/Pictures/TrussPhoto";
        }
    }

    // 2. Ensure catalog directories exist + migrate from legacy paths
    AppPaths::ensureCatalogDirectories(catalogPath_);
    AppPaths::migrateFromLegacy(catalogPath_);

    // 3. Load catalog settings
    catalogSettings_.load(catalogPath_ + "/catalog.json");

    // 4. Determine RAW storage path
    string rawStorage = catalogSettings_.rawStoragePath;
    if (!AppConfig::rawDir.empty()) {
        rawStorage = AppConfig::rawDir;
    }
    if (rawStorage.empty()) {
        rawStorage = catalogPath_ + "/originals";
    }
    fs::create_directories(rawStorage);

    // 5. Configure provider
    provider_.setCatalogDir(catalogPath_);
    provider_.setRawStoragePath(rawStorage);
    provider_.setJsonMigrationPath(catalogPath_ + "/library.json");
    provider_.setServerUrl(catalogSettings_.serverUrl);
    provider_.setApiKey(catalogSettings_.apiKey);

    // Configure the replication engine (empty serverUrl = local-only, no-op)
    syncEngine_.setup(&provider_);
    syncEngine_.configure(catalogSettings_.serverUrl, catalogSettings_.apiKey);

    // 6. Load library (instant display from previous session)
    bool hasLibrary = provider_.loadLibrary();
    provider_.loadCollections();

    // 6b. Import from Lightroom Classic catalog (if --import-lrcat specified)
    if (!AppConfig::importLrcatPath.empty()) {
        auto result = LrcatImporter::import(AppConfig::importLrcatPath);
        int added = provider_.importReferences(result.entries);
        if (added > 0) hasLibrary = true;

        int facesAdded = provider_.importFaces(result.faces);

        // Import collections
        provider_.importCollections(result.collections, result.collectionImages);

        logNotice() << "[LrcatImport] imported=" << added
                    << " total=" << result.stats.totalImages
                    << " missing_files=" << result.stats.missingFile
                    << " faces=" << facesAdded
                    << " persons=" << result.stats.persons
                    << " collections=" << result.stats.collections;

        // Resolve stacks after lrcat import (RAW+JPG, Live Photo grouping)
        provider_.resolveStacks();

        // Backfill EXIF metadata for imported references
        int exifQueued = provider_.queueAllMissingExifData();
        if (exifQueued > 0) {
            logNotice() << "[LrcatImport] EXIF backfill queued: " << exifQueued;
        }
    }

    // 6c. Backfill develop parameters from LR text blob (one-time)
    provider_.backfillDevelopSettings();

    // 6d. Import Obsidian text memos (CLI --import-obsidian + configured vault folders)
    if (!AppConfig::importObsidianPath.empty()) {
        auto& v = catalogSettings_.memoImportPaths;
        if (find(v.begin(), v.end(), AppConfig::importObsidianPath) == v.end()) {
            v.push_back(AppConfig::importObsidianPath);
            catalogSettings_.save();
        }
    }
    if (!catalogSettings_.memoImportPaths.empty()) {
        auto memoRes = ObsidianImporter::importPaths(provider_, catalogSettings_.memoImportPaths);
        if (memoRes.added > 0 || memoRes.updated > 0) hasLibrary = true;
    }
    // Build photo<->text links from whatever text entries are now loaded
    provider_.rebuildTextLinks();

    // 7. Save bootstrap (remember catalog path for next launch)
    bootstrap_.lastCatalogPath = catalogPath_;
    bootstrap_.save(AppPaths::appConfigPath());

    if (AppConfig::serverMode) {
        // === Server mode setup ===
        serverConfig_.load(catalogPath_ + "/server_config.json");
        serverConfig_.generateKeyIfMissing();
        serverConfig_.save();

        int port = AppConfig::serverPort;
        server_.setup(provider_, catalogPath_ + "/thumbnail_cache");
        server_.start(port, serverConfig_.apiKey);

        // Start ExportQueue in CPU mode (no GPU)
        string profileDir = string(getenv("HOME") ? getenv("HOME") : ".") + "/.trussc/profiles";
        exportQueue_.setProfileDir(profileDir);
        exportQueue_.setCpuMode(true);
        exportQueue_.start();
        exportThumbnailReadyListener_ = exportQueue_.thumbnailReady.listen([this](string& pid) {
            provider_.updateThumbnailPath(pid, provider_.getThumbnailCachePath(pid));
        });

        // Consolidate library if requested
        if (AppConfig::consolidate) {
            provider_.consolidateLibrary();
            logNotice() << "[Server] Consolidating library (" << provider_.getConsolidateTotal() << " files)";
        }

        // Queue thumbnail generation if requested
        if (AppConfig::generateThumbnails) {
            int queued = 0;
            for (auto& [id, entry] : provider_.photos()) {
                if (entry.isText() || entry.deletedAt > 0) continue;
                string thumbPath = provider_.getThumbnailCachePath(id);
                if (thumbPath.empty()) continue;
                if (fs::exists(thumbPath)) continue;

                ExportJobRequest req;
                req.type = ExportJobType::Thumbnail;
                req.photoId = id;
                req.outPath = thumbPath;
                req.settings.maxEdge = THUMBNAIL_MAX_SIZE;
                req.settings.quality = THUMBNAIL_JPEG_QUALITY;
                req.entry = entry;
                req.spPath = entry.localSmartPreviewPath;
                req.rawPath = entry.localPath;
                req.lensCorrectionParams = entry.lensCorrectionParams;
                exportQueue_.enqueueThumbnail(req);
                queued++;
            }
            if (queued > 0) {
                logNotice() << "[Server] Queued " << queued << " thumbnail generations";
            }
        }

        // Queue smart preview generation if requested
        if (AppConfig::generateSP) {
            int queued = provider_.queueAllMissingSP();
            if (queued > 0) {
                logNotice() << "[Server] Queued " << queued << " smart preview generations";
            }
        }

        logNotice() << "=== TrussPhoto Server ===";
        logNotice() << "Port: " << port;
        logNotice() << "API Key: " << serverConfig_.apiKey;
        logNotice() << "Catalog: " << catalogPath_;
        logNotice() << "RAW Storage: " << rawStorage;
        logNotice() << "Photos: " << provider_.getCount();
        if (AppConfig::hasPathRemap()) {
            for (auto& [from, to] : AppConfig::pathRemaps) {
                logNotice() << "Path remap: " << from << " -> " << to;
            }
        }
        return;
    }

    // === GUI mode setup (below) ===

    // 4b. Create status bar (bottom bar — added early so it draws behind everything)
    statusBar_ = make_shared<StatusBar>();
    addChild(statusBar_);

    // 5. Create ViewManager (owns Grid, Single, Map, Related, People views)
    viewManager_ = make_shared<ViewManager>();
    addChild(viewManager_);

    // Build ViewContext
    viewCtx_.provider = &provider_;
    viewCtx_.grid = viewManager_->gridView()->grid();
    viewCtx_.cmdDown = &cmdDown_;
    viewCtx_.shiftDown = &shiftDown_;
    viewCtx_.redraw = [this](int frames) { redraw(frames); };

    // 5a. Create search bar
    searchBar_ = make_shared<SearchBar>();
    addChild(searchBar_);

    searchListener_ = searchBar_->searched.listen([this](string& query) {
        auto g = grid();
        if (!g) return;

        auto parsed = SearchBar::parseQuery(query);

        // Clear previous geo filter
        g->clearGeoBBox();

        if (query.empty()) {
            // Empty query: clear all filters
            g->clearClipResults();
            g->clearTextMatchIds();
            g->setTextFilter("");
            g->populate(provider_);
        } else if (parsed.location.empty()) {
            // Text-only search (no @location)
            runTextSearch(g, parsed.text);
        } else {
            // Has @location → async Nominatim query
            // Don't search yet — wait for geo result, then search with bbox + text together
            searchLocation(parsed.location, parsed.text);
        }
        redraw();
    });

    // 5b. Create sidebar tabs + folder tree + collection tree
    sidebarTabs_ = make_shared<SidebarTabs>();
    addChild(sidebarTabs_);

    folderTree_ = make_shared<FolderTree>();
    addChild(folderTree_);

    collectionTree_ = make_shared<CollectionTree>();
    addChild(collectionTree_);
    collectionTree_->setActive(false); // start hidden (Folders tab active)

    folderTree_->onFolderSelected = [this](const string& path) {
        grid()->setFilterPath(path);
        grid()->clearFilterPhotoIds();
        grid()->populate(provider_);
        redraw();
    };

    collectionTree_->onCollectionSelected = [this](int collectionId) {
        auto g = grid();
        if (!g) return;
        g->setFilterPath(""); // clear folder filter
        if (collectionId <= 0) {
            g->clearFilterPhotoIds();
        } else {
            auto ids = provider_.getCollectionPhotoIds(collectionId);
            if (ids.empty()) {
                // Empty collection (or smart collection with no static members)
                // Use a sentinel ID that matches nothing to show 0 results
                g->setFilterPhotoIds({"__empty_collection__"});
            } else {
                g->setFilterPhotoIds(unordered_set<string>(ids.begin(), ids.end()));
            }
        }
        g->populate(provider_);
        redraw();
    };

    sidebarTabListener_ = sidebarTabs_->tabChanged.listen([this](int& tab) {
        sidebarTab_ = tab;
        folderTree_->setActive(tab == 0 && showSidebar_);
        collectionTree_->setActive(tab == 1 && showSidebar_);
        // Reset grid filter when switching tabs
        auto g = grid();
        if (g) {
            g->setFilterPath("");
            g->clearFilterPhotoIds();
            g->populate(provider_);
        }
        if (tab == 0) {
            folderTree_->clearSelection();
        } else {
            collectionTree_->clearSelection();
        }
        updateLayout();
        redraw();
    });

    // Collection tree: right-click context menu
    collectionContextMenuListener_ = collectionTree_->contextMenuRequested.listen(
        [this](ContextMenu::Ptr& menu) { showContextMenu(menu); });

    collectionTree_->onRenameRequested = [this](int collectionId, const string& currentName) {
        if (!nameOverlay_) return;
        nameOverlay_->onConfirm = [this, collectionId](const string& newName) {
            provider_.renameCollection(collectionId, newName);
            collectionTree_->buildTree(provider_.getCollections());
            nameOverlay_->hide();
            redraw();
        };
        nameOverlay_->onCancel = [this]() { nameOverlay_->hide(); redraw(); };
        nameOverlay_->setSize(getWindowWidth(), getWindowHeight());
        nameOverlay_->show(currentName, "Collection name");
        redraw();
    };

    collectionTree_->onCreateRequested = [this](int parentId) {
        if (!nameOverlay_) return;
        nameOverlay_->onConfirm = [this, parentId](const string& name) {
            provider_.createCollection(name, parentId);
            collectionTree_->buildTree(provider_.getCollections());
            nameOverlay_->hide();
            redraw();
        };
        nameOverlay_->onCancel = [this]() { nameOverlay_->hide(); redraw(); };
        nameOverlay_->setSize(getWindowWidth(), getWindowHeight());
        nameOverlay_->show("", "New collection name");
        redraw();
    };

    collectionTree_->onDeleteRequested = [this](int collectionId, const string& name) {
        string msg = "Delete collection \"" + name + "\"?\nPhotos will not be deleted.";
        if (confirmDialog("Delete Collection", msg)) {
            provider_.deleteCollection(collectionId);
            collectionTree_->buildTree(provider_.getCollections());
            if (collectionTree_->getSelectedId() == collectionId) {
                collectionTree_->clearSelection();
            }
            redraw();
        }
    };

    collectionTree_->hasSelectedPhotos = [this]() -> bool {
        return grid() && grid()->hasSelection();
    };

    collectionTree_->onAddSelectedPhotos = [this](int collectionId) {
        if (!grid()) return;
        auto ids = grid()->getSelectedIds();
        if (ids.empty()) return;
        provider_.addToCollection(collectionId, ids);
        collectionTree_->buildTree(provider_.getCollections());
        logNotice() << "[Collection] Added " << ids.size()
                    << " photos to collection " << collectionId;
        redraw();
    };

    // Name edit overlay (shared modal for rename/create)
    nameOverlay_ = make_shared<NameEditOverlay>();
    loadJapaneseFont(nameOverlayFont_, 14);
    nameOverlay_->fontRef = &nameOverlayFont_;
    addChild(nameOverlay_);
    nameOverlay_->setActive(false);

    // Build collection tree if we have collections
    if (!provider_.getCollections().empty()) {
        collectionTree_->buildTree(provider_.getCollections());
    }

    // 5c. Configure map view callbacks
    auto mapView = viewManager_->mapView();
    mapView->setTileCacheDir(catalogPath_ + "/tile_cache");
    mapView->onPinClick = [this](int index, const string& photoId) {
        auto* entry = provider_.getPhoto(photoId);
        if (!entry) return;
        if (metadataPanel_) {
            metadataPanel_->setPhoto(entry);
            metadataPanel_->setStyleProfileStatus(
                viewManager_->singleView()->hasProfileFor(entry->camera, entry->creativeStyle));
            Pixels thumbPixels;
            if (!entry->isText() && provider_.getThumbnail(photoId, thumbPixels)) {
                Texture tex;
                tex.allocate(thumbPixels, TextureUsage::Immutable, false);
                metadataPanel_->setThumbnail(std::move(tex));
            } else {
                metadataPanel_->clearThumbnail();
            }
        }
        redraw();
    };
    mapView->onPinDoubleClick = [this](int index, const string& photoId) {
        (void)index;   // map list order is not guaranteed to match the grid's
        auto* entry = provider_.getPhoto(photoId);
        if (!entry || entry->isText()) return;
        auto g = grid();
        for (int i = 0; i < (int)g->getPhotoIdCount(); i++) {
            if (g->getPhotoId(i) == photoId) {
                viewManager_->showFullImage(i);
                applyModeLayout();
                break;
            }
        }
    };
    mapView->onRedraw = [this]() { redraw(); };
    mapView->cmdDownRef = &cmdDown_;
    mapView->shiftDownRef = &shiftDown_;
    mapView->onGeotagConfirm = [this](const string& photoId, double lat, double lon) {
        provider_.setGps(photoId, lat, lon);
        logNotice() << "[MapView] Geotag confirmed: " << photoId
                     << " lat=" << lat << " lon=" << lon;
    };

    // 5c2. Configure related view callbacks
    auto relatedView = viewManager_->relatedView();
    relatedView->onPhotoClick = [this](const string& photoId) {
        auto* entry = provider_.getPhoto(photoId);
        if (!entry) return;
        if (metadataPanel_) {
            metadataPanel_->setPhoto(entry);
            metadataPanel_->setStyleProfileStatus(
                viewManager_->singleView()->hasProfileFor(entry->camera, entry->creativeStyle));
            Pixels thumbPixels;
            if (!entry->isText() && provider_.getThumbnail(photoId, thumbPixels)) {
                Texture tex;
                tex.allocate(thumbPixels, TextureUsage::Immutable, false);
                metadataPanel_->setThumbnail(std::move(tex));
            } else {
                metadataPanel_->clearThumbnail();
            }
        }
        redraw();
    };
    relatedView->onCenterDoubleClick = [this](const string& photoId) {
        auto g = grid();
        for (int i = 0; i < (int)g->getPhotoIdCount(); i++) {
            if (g->getPhotoId(i) == photoId) {
                viewManager_->showFullImage(i);
                applyModeLayout();
                return;
            }
        }
    };
    relatedView->onRedraw = [this]() { redraw(); };

    // 5c3. Configure people view callbacks
    auto peopleView = viewManager_->peopleView();
    peopleView->onRedraw = [this]() { redraw(); };
    peopleView->cmdDownRef = &cmdDown_;
    peopleView->shiftDownRef = &shiftDown_;
    peopleView->onFaceSelect = [this](const string& photoId) {
        auto* e = provider_.getPhoto(photoId);
        if (e && metadataPanel_) {
            metadataPanel_->setPhoto(e);
            metadataPanel_->setStyleProfileStatus(
                viewManager_->singleView()->hasProfileFor(e->camera, e->creativeStyle));
            Pixels thumbPixels;
            if (!e->isText() && provider_.getThumbnail(photoId, thumbPixels)) {
                Texture tex;
                tex.allocate(thumbPixels, TextureUsage::Immutable, false);
                metadataPanel_->setThumbnail(std::move(tex));
            } else {
                metadataPanel_->clearThumbnail();
            }
        }
        redraw();
    };
    peopleView->onOverlayUpdate = [this](const vector<OverlayRect>& overlays) {
        if (metadataPanel_) metadataPanel_->setOverlays(overlays);
        redraw();
    };
    peopleView->onFaceDoubleClick = [this](const string& photoId) {
        auto g = grid();
        for (int i = 0; i < (int)g->getPhotoIdCount(); i++) {
            if (g->getPhotoId(i) == photoId) {
                viewManager_->showFullImage(i);
                applyModeLayout();
                return;
            }
        }
    };

    // 5d. Create metadata panel (right sidebar)
    metadataPanel_ = make_shared<MetadataPanel>();
    addChild(metadataPanel_);

    // 5d2. Create develop panel (right sidebar, exclusive with metadata)
    developPanel_ = make_shared<DevelopPanel>();
    addChild(developPanel_);
    developPanel_->setActive(false);

    developListener_ = developPanel_->settingsChanged.listen([this]() {
        auto sv = viewManager_->singleView();
        if (viewMode() == ViewMode::Single && sv) {
            sv->onDevelopChanged(developPanel_->getExposure(),
                                 developPanel_->getTemperature(),
                                 developPanel_->getTint(),
                                 developPanel_->getContrast(),
                                 developPanel_->getHighlights(),
                                 developPanel_->getShadows(),
                                 developPanel_->getWhites(),
                                 developPanel_->getBlacks(),
                                 developPanel_->getVibrance(),
                                 developPanel_->getSaturation(),
                                 developPanel_->getChromaDenoise(),
                                 developPanel_->getLumaDenoise());
        }
    });

    // Set metadataPanel in ViewContext after creation
    viewCtx_.metadataPanel = metadataPanel_;
    viewManager_->setContext(viewCtx_);

    // Crop exit: Done/Cancel buttons, Enter and ESC all fire doneEvent.
    // Wired once here — panel visibility is derived by updateLayout().
    cropDoneListener_ = viewManager_->cropView()->doneEvent.listen([this]() {
        viewManager_->switchTo(ViewMode::Single);
        applyModeLayout();
    });

    // 5e. Create pane toggle buttons
    leftToggle_ = make_shared<PaneToggle>();
    addChild(leftToggle_);
    leftToggleListener_ = leftToggle_->clicked.listen([this]() {
        showSidebar_ = !showSidebar_;
        float from = leftPaneWidth_;
        float to = showSidebar_ ? sidebarWidth_ : 0;
        leftTween_.from(from).to(to).duration(0.2f).ease(EaseType::Cubic, EaseMode::Out).start();
    });

    rightToggle_ = make_shared<PaneToggle>();
    addChild(rightToggle_);
    rightToggleListener_ = rightToggle_->clicked.listen([this]() {
        showMetadata_ = !showMetadata_;
        float from = rightPaneWidth_;
        float to = showMetadata_ ? metadataWidth_ : 0;
        rightTween_.from(from).to(to).duration(0.2f).ease(EaseType::Cubic, EaseMode::Out).start();
    });

    // Apply final pane width when tweens complete (update loop only polls isPlaying)
    leftTweenDoneListener_ = leftTween_.complete->listen([this]() {
        leftPaneWidth_ = leftTween_.getValue();
        updateLayout();
        redraw();
    });
    rightTweenDoneListener_ = rightTween_.complete->listen([this]() {
        rightPaneWidth_ = rightTween_.getValue();
        updateLayout();
        redraw();
    });
    leftPaneWidth_ = showSidebar_ ? sidebarWidth_ : 0;
    rightPaneWidth_ = showMetadata_ ? metadataWidth_ : 0;

    updateLayout();

    gridClickListener_ = grid()->itemClicked.listen([this](int& index) {
        auto now = chrono::steady_clock::now();
        bool isDoubleClick = (index == lastClickIndex_ &&
            chrono::duration_cast<chrono::milliseconds>(now - lastClickTime_).count() < 400);
        lastClickTime_ = now;
        lastClickIndex_ = index;

        auto g = grid();
        auto* clicked = provider_.getPhoto(g->getPhotoId(index));
        bool isMemo = clicked && clicked->isText();
        if (shiftDown_) {
            int anchor = g->getSelectionAnchor();
            if (anchor >= 0) {
                if (!cmdDown_) g->clearSelection();
                g->selectRange(anchor, index, true);
            } else {
                if (!cmdDown_) g->clearSelection();
                g->toggleSelection(index);
            }
            updateMetadataPanel();
        } else if (cmdDown_) {
            g->toggleSelection(index);
            updateMetadataPanel();
        } else if (isDoubleClick && !isMemo) {
            // (Memo cards stay selected on double-click until a memo view exists)
            g->clearSelection();
            viewManager_->showFullImage(index);
            applyModeLayout();
        } else {
            g->clearSelection();
            g->toggleSelection(index);
            updateMetadataPanel();
        }
    });

    // Context menu callbacks
    gridContextMenuListener_ = grid()->contextMenuRequested.listen([this](ContextMenu::Ptr& menu) {
        showContextMenu(menu);
    });
    gridRepairListener_ = grid()->repairRequested.listen([this]() { repairLibrary(); });
    gridConsolidateListener_ = grid()->consolidateRequested.listen([this]() { consolidateLibrary(); });
    gridUpdateThumbnailListener_ = grid()->updateThumbnailRequested.listen([this](string& photoId) {
        auto* entry = provider_.getPhoto(photoId);
        if (!entry) return;

        ExportJobRequest req;
        req.type = ExportJobType::Thumbnail;
        req.photoId = photoId;
        req.outPath = provider_.getThumbnailCachePath(photoId);
        req.settings.maxEdge = THUMBNAIL_MAX_SIZE;
        req.settings.quality = THUMBNAIL_JPEG_QUALITY;
        req.entry = *entry;
        req.spPath = entry->localSmartPreviewPath;
        req.rawPath = entry->localPath;
        req.lensCorrectionParams = entry->lensCorrectionParams;
        exportQueue_.enqueueThumbnail(req);
        logNotice() << "[Thumbnail] Queued background update: " << photoId;
    });
    gridDeleteListener_ = grid()->deleteRequested.listen([this](vector<string>& ids) {
        deleteWithConfirm(ids);
    });
    // A repopulate (memo toggle, sync, import) can shift grid indices under an
    // open single view: re-find its photo, or fall back to the grid if it is gone.
    gridPopulatedListener_ = grid()->populated.listen([this]() {
        if (!viewManager_) return;
        auto mode = viewMode();
        if (mode != ViewMode::Single && mode != ViewMode::Crop) return;
        if (!viewManager_->singleView()->reresolveIndex()) {
            logNotice() << "[Grid] Shown photo left the grid; returning to grid view";
            viewManager_->switchTo(ViewMode::Grid);
            applyModeLayout();
        }
    });
    viewManager_->singleView()->onContextMenu = [this](ContextMenu::Ptr menu) {
        showContextMenu(menu);
    };
    viewManager_->singleView()->onThumbnailGenerated = [this](const string& photoId) {
        auto g = grid();
        if (g) g->reloadItemThumbnail(photoId);
    };

    // 5f. Start background export queue
    string profileDir = string(getenv("HOME") ? getenv("HOME") : ".") + "/.trussc/profiles";
    exportQueue_.setProfileDir(profileDir);
    exportQueue_.start();
    exportThumbnailReadyListener_ = exportQueue_.thumbnailReady.listen([this](string& pid) {
        string thumbPath = provider_.getThumbnailCachePath(pid);
        provider_.updateThumbnailPath(pid, thumbPath);
        auto g = grid();
        if (g) g->reloadItemThumbnail(pid);
        // Phase B: distribute the edit-baked thumbnail to the server
        if (catalogSettings_.hasServer() && !thumbPath.empty() && fs::exists(thumbPath)) {
            uploadQueue_.enqueueThumbnail(pid, thumbPath);
        }
        redraw();
    });

    // Phase B: distribute locally generated smart previews to the server
    provider_.onSmartPreviewGenerated = [this](const string& id, const string& spPath) {
        if (catalogSettings_.hasServer() && !spPath.empty() && fs::exists(spPath)) {
            uploadQueue_.enqueuePreview(id, spPath);
        }
    };
    exportDoneListener_ = exportQueue_.exportDone.listen([this](ExportResult& r) {
        if (r.type == ExportJobType::Jpeg) {
            if (r.success) {
                logNotice() << "[ExportQueue] Exported: " << r.outPath;
            } else {
                logWarning() << "[ExportQueue] Export failed: " << r.photoId;
            }
        }
        if (exportQueue_.isIdle() && statusBar_) {
            statusBar_->clearTask("Export");
        }
        redraw();
    });

    // Display previous library immediately
    if (hasLibrary && provider_.getCount() > 0) {
        grid()->populate(provider_);
        rebuildFolderTree();
        if (collectionTree_ && !provider_.getCollections().empty()) {
            collectionTree_->buildTree(provider_.getCollections());
        }
    }

    // 6. Start upload queue (only if server configured)
    if (catalogSettings_.hasServer()) {
        uploadQueue_.setServerUrl(catalogSettings_.serverUrl);
        uploadQueue_.setApiKey(catalogSettings_.apiKey);
        uploadQueue_.start();
        needsServerSync_ = true;
    }

    // 7b. Initial status bar state
    if (catalogSettings_.hasServer()) {
        statusBar_->setServerStatus("Offline", Color(0.6f, 0.35f, 0.35f));
    } else {
        statusBar_->setServerStatus("Local", Color(0.5f, 0.5f, 0.55f));
    }
    statusBar_->setPhotoCount(provider_.getCount());

    // 8. MCP tools
    // Input-injection tools (mouse/key) for MCP automation — opt-in in TrussC
    if (const char* mcpEnv = getenv("TRUSSC_MCP"); mcpEnv && string(mcpEnv) == "1") {
        mcp::registerDebuggerTools();
    }

    mcp::tool("load_folder", "Load a folder containing images")
        .arg<string>("path", "Path to folder")
        .bind([this](const json& args) {
            string path = args.at("path").get<string>();
            filesDropped({path});
            return json{
                {"status", "ok"},
                {"count", (int)provider_.getCount()}
            };
        });

    mcp::tool("set_server", "Set server URL and API key (empty URL to disable)")
        .arg<string>("url", "Server URL (e.g. http://localhost:8080)")
        .arg<string>("apiKey", "API key for authentication", false)
        .bind([this](const json& args) {
            string url = args.at("url").get<string>();
            string key = args.contains("apiKey") ? args["apiKey"].get<string>() : "";
            configureServer(url, key);
            return json{{"status", "ok"}, {"serverUrl", url}};
        });

    mcp::tool("repair_library", "Validate library and scan for unregistered files")
        .bind([this]() {
            int missing = provider_.validateLibrary();
            int added = provider_.scanLibraryFolder();
            if (missing > 0 || added > 0) {
                grid()->populate(provider_);
                rebuildFolderTree();
            }
            if (catalogSettings_.hasServer() && !syncInProgress_) {
                needsServerSync_ = true;
            }
            return json{
                {"status", "ok"},
                {"missing", missing},
                {"added", added},
                {"total", (int)provider_.getCount()}
            };
        });

    mcp::tool("set_rating", "Set rating for a photo (0-5)")
        .arg<string>("id", "Photo ID")
        .arg<int>("rating", "Rating value 0-5")
        .bind([this](const json& args) {
            string id = args.at("id").get<string>();
            int rating = args.at("rating").get<int>();
            if (!provider_.setRating(id, rating)) {
                return json{{"status", "error"}, {"message", "Photo not found"}};
            }
            return json{{"status", "ok"}, {"id", id}, {"rating", rating}};
        });

    mcp::tool("set_memo", "Set memo/description for a photo")
        .arg<string>("id", "Photo ID")
        .arg<string>("memo", "Memo text (markdown)")
        .bind([this](const json& args) {
            string id = args.at("id").get<string>();
            string memo = args.at("memo").get<string>();
            if (auto* e = provider_.getPhoto(id); e && e->isText()) {
                // Re-import from the vault would silently overwrite the edit
                return json{{"status", "error"}, {"message", "Memo text is owned by its Obsidian note"}};
            }
            if (!provider_.setMemo(id, memo)) {
                return json{{"status", "error"}, {"message", "Photo not found"}};
            }
            return json{{"status", "ok"}, {"id", id}};
        });

    mcp::tool("set_tags", "Set tags for a photo")
        .arg<string>("id", "Photo ID")
        .arg<string>("tags", "JSON array of tag strings")
        .bind([this](const json& args) {
            string id = args.at("id").get<string>();
            string tags = args.at("tags").get<string>();
            if (auto* e = provider_.getPhoto(id); e && e->isText()) {
                return json{{"status", "error"}, {"message", "Memo tags are owned by its Obsidian note"}};
            }
            if (!provider_.setTags(id, tags)) {
                return json{{"status", "error"}, {"message", "Photo not found"}};
            }
            return json{{"status", "ok"}, {"id", id}};
        });

    mcp::tool("consolidate_library", "Reorganize library into date-based directory structure")
        .bind([this]() {
            if (provider_.isConsolidateRunning()) {
                return json{{"status", "error"}, {"message", "Already running"}};
            }
            provider_.consolidateLibrary();
            return json{
                {"status", "ok"},
                {"total", provider_.getConsolidateTotal()}
            };
        });

    mcp::tool("generate_embeddings", "Generate CLIP embeddings for all photos without one")
        .bind([this]() {
            if (!provider_.isEmbedderReady()) {
                return json{{"status", "error"}, {"message", "Embedder not ready"}};
            }
            int queued = provider_.queueAllMissingEmbeddings();
            return json{
                {"status", "ok"},
                {"queued", queued}
            };
        });

    mcp::tool("generate_smart_previews", "Generate smart previews for all photos without one")
        .bind([this]() {
            int queued = provider_.queueAllMissingSP();
            return json{
                {"status", "ok"},
                {"queued", queued}
            };
        });

    mcp::tool("relink_photos", "Find and relink missing photos from a folder")
        .arg<string>("folder", "Folder path to search for missing files")
        .bind([this](const json& args) {
            string folder = args.at("folder").get<string>();
            int missing = provider_.validateLibrary();
            int relinked = provider_.relinkFromFolder(folder);
            if (relinked > 0) {
                grid()->populate(provider_);
                rebuildFolderTree();
            }
            return json{
                {"status", "ok"},
                {"missing", missing},
                {"relinked", relinked}
            };
        });

    mcp::tool("import_obsidian", "Import Obsidian text memos from a vault folder (or configured folders)")
        .arg<string>("path", "Vault folder to import (optional; added to catalog config)", false)
        .bind([this](const json& args) {
            if (args.contains("path") && !args["path"].get<string>().empty()) {
                string p = args["path"].get<string>();
                auto& v = catalogSettings_.memoImportPaths;
                if (find(v.begin(), v.end(), p) == v.end()) {
                    v.push_back(p);
                    catalogSettings_.save();
                }
            }
            auto res = ObsidianImporter::importPaths(provider_, catalogSettings_.memoImportPaths);
            provider_.rebuildTextLinks();
            provider_.embedMissingTextEntries();
            if (grid()) grid()->populate(provider_);
            rebuildFolderTree();
            redraw();
            return json{
                {"status", "ok"},
                {"scanned", res.scanned},
                {"added", res.added},
                {"updated", res.updated},
                {"count", (int)provider_.getCount()}
            };
        });

    mcp::tool("set_show_text", "Show or hide memo cards in the grid")
        .arg<bool>("show", "true to interleave memo cards with photos")
        .bind([this](const json& args) {
            bool show = args.at("show").get<bool>();
            if (viewMode() != ViewMode::Grid) {
                return json{{"status", "error"}, {"message", "Only available in the grid view"}};
            }
            if (auto g = grid()) {
                g->setShowText(show);
                g->populate(provider_);
            }
            redraw();
            return json{{"status", "ok"}, {"show", show},
                        {"gridCount", grid() ? (int)grid()->getPhotoIdCount() : 0}};
        });

    mcp::tool("search", "Run a grid search like the search bar (empty query clears it)")
        .arg<string>("query", "Search text (no @place support here)")
        .bind([this](const json& args) {
            string query = args.at("query").get<string>();
            auto g = grid();
            if (!g) return json{{"status", "error"}, {"message", "no grid"}};
            g->clearGeoBBox();
            runTextSearch(g, query);
            redraw();
            return json{{"status", "ok"}, {"count", (int)g->getPhotoIdCount()}};
        });

    mcp::tool("get_grid", "List the grid's entries in display order (photos and memo cards)")
        .bind([this]() {
            json items = json::array();
            if (auto g = grid()) {
                for (int i = 0; i < (int)g->getPhotoIdCount(); i++) {
                    const string& id = g->getPhotoId(i);
                    auto* e = provider_.getPhoto(id);
                    items.push_back({{"id", id}, {"type", e && e->isText() ? "memo" : "media"}});
                }
            }
            return json{{"status", "ok"}, {"count", (int)items.size()}, {"items", items},
                        {"showText", grid() ? grid()->isShowText() : false}};
        });

    mcp::tool("open_photo", "Open a grid entry in the single view (memos do not open)")
        .arg<string>("id", "Entry id as listed by get_grid")
        .bind([this](const json& args) {
            string id = args.at("id").get<string>();
            auto g = grid();
            int index = -1;
            for (int i = 0; g && i < (int)g->getPhotoIdCount(); i++) {
                if (g->getPhotoId(i) == id) { index = i; break; }
            }
            if (index >= 0) {
                viewManager_->showFullImage(index);
                applyModeLayout();
                redraw();
            }
            bool single = viewMode() == ViewMode::Single;
            return json{{"status", index >= 0 ? "ok" : "not_found"}, {"single", single},
                        {"current", single ? viewManager_->singleView()->currentPhotoId() : ""}};
        });

    mcp::tool("get_text_links", "List memo -> photo links (derived from capture time)")
        .bind([this]() {
            json links = json::object();
            for (const auto& [tid, pids] : provider_.textLinks()) links[tid] = pids;
            return json{{"status", "ok"}, {"count", (int)links.size()}, {"links", links}};
        });

    // 9. CLIP embedder (async: downloads model in background if needed)
    provider_.initEmbedder(AppPaths::modelsDir());

    // 9.5 Face detection models (InsightFace SCRFD + ArcFace)
    {
        string md = AppPaths::modelsDir() + "/";
        provider_.initFaceModels(md + "det_10g.onnx",
                                 md + "w600k_r50.onnx");
    }

    // 10. SingleView init (camera profiles, LUT shader, lens correction)
    // Primary: ~/.trussc/profiles/ (user DCP/cube), fallback: bin/data/profiles/ (bundled cube)
    viewManager_->singleView()->init(profileDir);
    viewManager_->singleView()->addProfileDir(getDataPath("profiles"));

    // Sync DevelopPanel sliders when photo changes
    viewManager_->singleView()->onDevelopRestored = [this](float exp, float temperature, float tint,
                                                            float contrast, float highlights, float shadows,
                                                            float whites, float blacks,
                                                            float vibrance, float saturation,
                                                            float chroma, float luma,
                                                            float asShotTemp, float asShotTint) {
        if (developPanel_ && showDevelop_) {
            developPanel_->setAsShotDefaults(asShotTemp, asShotTint);
            developPanel_->setValues(exp, temperature, tint,
                                     contrast, highlights, shadows, whites, blacks,
                                     vibrance, saturation,
                                     chroma, luma);
            developPanel_->setNrEnabled(viewManager_->singleView()->isRawImage());
        }
    };

    // 11. Fonts
    loadJapaneseFont(font_, 14);
    loadJapaneseFont(fontSmall_, 12);

    // 14. Setup event driven mode
    setIndependentFps(VSYNC, 0);

    logNotice() << "TrussPhoto ready - Catalog: " << catalogPath_;
}

void tcApp::update() {
    if (AppConfig::serverMode) {
        provider_.processCopyResults();
        provider_.processConsolidateResults();
        provider_.processSPResults();

        // ExportQueue: drain results (CPU mode)
        exportQueue_.processMainThread();

        // Continuous derived-data generation: when idle, pick up any originals
        // (e.g. freshly uploaded) that are still missing a thumbnail or SP.
        static int genTick = 0;
        if (++genTick % 5 == 0 && exportQueue_.isIdle() &&
            !provider_.isSPGenerationRunning()) {
            generateServerDerivedData();
        }

        // Periodic progress logging
        if (!exportQueue_.isIdle()) {
            int done = exportQueue_.completedCount();
            int total = exportQueue_.totalCount();
            if (done > 0 && done % 100 == 0) {
                logNotice() << "[Server] Export progress: " << done << "/" << total;
            }
        }
        return;
    }

    // Animate pane tweens (Tween self-updates via events().update)
    {
        bool animating = false;
        if (leftTween_.isPlaying()) {
            leftPaneWidth_ = leftTween_.getValue();
            animating = true;
        }
        if (rightTween_.isPlaying()) {
            rightPaneWidth_ = rightTween_.getValue();
            animating = true;
        }
        if (animating) {
            updateLayout();
            redraw();
        }
    }

    // Launch server sync in background thread (non-blocking)
    if (needsServerSync_ && !syncInProgress_) {
        needsServerSync_ = false;
        syncInProgress_ = true;
        syncCompleted_ = false;

        if (syncThread_.joinable()) syncThread_.join();
        syncThread_ = thread([this]() {
            syncEngine_.sync();
            syncInProgress_ = false;
            syncCompleted_ = true;
        });
    }

    // Process sync completion on main thread
    if (syncCompleted_) {
        syncCompleted_ = false;
        // Apply pulled changes (field-level LWW + tombstones) on the main thread.
        syncEngine_.processResults();
        enqueueLocalOnlyPhotos();

        // Update status bar after sync
        statusBar_->setPhotoCount(provider_.getCount());
        if (catalogSettings_.hasServer()) {
            if (provider_.isServerConnected()) {
                statusBar_->setServerStatus("Server", Color(0.3f, 0.8f, 0.4f));
            } else {
                statusBar_->setServerStatus("Offline", Color(0.6f, 0.35f, 0.35f));
            }
        }

        auto g = grid();
        if (provider_.getCount() > 0 && g->getItemCount() != provider_.getCount()) {
            provider_.rebuildTextLinks();   // pulled rows may be memos or their photos
            g->populate(provider_, true);
            rebuildFolderTree();
            redraw();
        }
    }

    // Process background file copies
    provider_.processCopyResults();
    statusBar_->setPhotoCount(provider_.getCount());

    // Process smart preview generation results
    provider_.processSPResults();
    if (provider_.isSPGenerationRunning()) {
        statusBar_->setTaskProgress("SP", provider_.getSPCompletedCount(), provider_.getSPTotalCount());
    } else {
        statusBar_->clearTask("SP");
    }

    // Auto-queue SP generation on startup (one-shot)
    if (!spQueued_) {
        spQueued_ = true;
        int queued = provider_.queueAllMissingSP();
        if (queued > 0) {
            logNotice() << "[SmartPreview] Auto-queued " << queued << " photos";
        }
    }

    // Process EXIF backfill results
    provider_.processExifBackfillResults();
    if (provider_.consumeExifTimesChanged()) {
        // Capture times / offsets arrived late: memo links and card positions move
        provider_.rebuildTextLinks();
        if (auto g = grid()) g->populate(provider_, true);
        redraw();
    }

    // Process WB backfill results
    provider_.processWbBackfillResults();

    // WB backfill is deferred — as-shot WB is extracted during RAW decode instead

    // Process embedding generation results
    provider_.processEmbeddingResults();
    if (provider_.isEmbeddingRunning()) {
        statusBar_->setTaskProgress("Embedding",
            provider_.getEmbeddingCompletedCount(), provider_.getEmbeddingTotalCount());
    } else {
        statusBar_->clearTask("Embedding");
    }

    // When embedder becomes ready, load cache and queue missing embeddings
    if (provider_.isEmbedderReady() && !embeddingsQueued_) {
        embeddingsQueued_ = true;
        provider_.loadEmbeddingCache();
        int queued = provider_.queueAllMissingEmbeddings();
        if (queued > 0) {
            logNotice() << "[CLIP] Queued " << queued << " photos for embedding";
        }
    }

    // Embed text entries once the SigLIP2 text encoder is ready (independent of
    // the image embedder). Text embeddings join findSimilar / searchByText.
    if (provider_.isTextEncoderReady() && !textEmbeddingsDone_) {
        textEmbeddingsDone_ = true;
        int n = provider_.embedMissingTextEntries();
        if (n > 0) logNotice() << "[TextEmbed] " << n << " text entries embedded";
    }

    // Unload vision model after all embeddings are generated (free ~340MB)
    if (embeddingsQueued_ && !visionModelUnloaded_ &&
        !provider_.isEmbeddingRunning() && provider_.isEmbedderReady()) {
        visionModelUnloaded_ = true;
        provider_.unloadVisionModel();
        logNotice() << "[CLIP] Vision model unloaded (all embeddings done)";
    }

    // Face detection pipeline: process results + auto re-queue
    provider_.processFaceDetectionResults();
    if (provider_.isFaceDetectionRunning()) {
        statusBar_->setTaskProgress("Faces",
            provider_.getFaceDetectionCompletedCount(), provider_.getFaceDetectionTotalCount());
    } else {
        statusBar_->clearTask("Faces");
    }

    if (provider_.isFaceModelsReady() && !provider_.isFaceDetectionRunning()) {
        int queued = provider_.queueAllMissingFaceDetections();
        if (queued > 0) {
            logNotice() << "[FaceDetection] Queued " << queued << " photos";
        }
    }

    // Redraw during background tasks + update FPS/RAM
    if (provider_.isEmbedderInitializing() || provider_.isSPGenerationRunning() ||
        provider_.isEmbeddingRunning() || provider_.isFaceDetectionRunning()) {
        statusBar_->setFps(getFrameRate());
        statusBar_->setRamGiB(StatusBar::measureRamGiB());
        redraw();
    }

    // Process consolidation results
    provider_.processConsolidateResults();
    if (provider_.isConsolidateRunning()) {
        statusBar_->setTaskProgress("Consolidate",
            provider_.getConsolidateProgress(), provider_.getConsolidateTotal());
    } else {
        statusBar_->clearTask("Consolidate");
    }

    // Process export queue (GPU render + readback on main thread)
    if (exportQueue_.processMainThread()) {
        redraw();
    }
    if (!exportQueue_.isIdle()) {
        statusBar_->setTaskProgress("Export",
            exportQueue_.completedCount(), exportQueue_.totalCount());
        redraw();
    }

    // Process background RAW load / video update
    if (viewMode() == ViewMode::Single || viewMode() == ViewMode::Crop) {
        viewManager_->singleView()->processRawLoadCompletion();
        if (viewMode() == ViewMode::Single) {
            viewManager_->singleView()->processVideoUpdate();
        }
    }

    // Process upload results
    UploadResult uploadResult;
    while (uploadQueue_.tryGetResult(uploadResult)) {
        SyncState newState = uploadResult.success
            ? SyncState::Synced
            : SyncState::LocalOnly;
        provider_.setSyncState(uploadResult.photoId, newState);
    }
    statusBar_->setUploadPending(uploadQueue_.getPendingCount());

    // Process geo search results (Nominatim)
    {
        lock_guard<mutex> lock(geoMutex_);
        if (geoResult_.valid) {
            geoResult_.valid = false;
            auto g2 = grid();
            if (g2) {
                g2->setGeoBBox(geoResult_.south, geoResult_.north,
                               geoResult_.west, geoResult_.east);
                runTextSearch(g2, geoResult_.textQuery);
                logNotice() << "[GeoSearch] bbox=["
                            << geoResult_.south << "," << geoResult_.north << ","
                            << geoResult_.west << "," << geoResult_.east << "]";
            }
            redraw();
        }
    }

    // Update sync state badges
    auto g = grid();
    if (g && g->updateSyncStates(provider_)) {
        redraw();
    }

    // Periodic server sync
    static int syncCounter = 0;
    if (catalogSettings_.hasServer() && ++syncCounter % 1800 == 0 && !syncInProgress_) {
        needsServerSync_ = true;
    }
}

void tcApp::draw() {
    if (AppConfig::serverMode) return;

    clear(0.06f, 0.06f, 0.08f);

    // Render develop shader to offscreen FBO (before Node tree draws)
    if (viewMode() == ViewMode::Single || viewMode() == ViewMode::Crop) {
        viewManager_->singleView()->renderDevelopFbo();
    }

    if (viewMode() == ViewMode::Grid) {
        // Show hint if no images
        if (provider_.getCount() == 0) {
            float leftW = effectiveLeftPaneWidth();
            float rightW = effectiveRightPaneWidth();
            float contentW = getWindowWidth() - leftW - rightW;
            float centerX = leftW + contentW * 0.5f;

            setColor(0.5f, 0.5f, 0.55f);
            string hint = "Drop a folder containing images";
            font_.drawString(hint, centerX, (getWindowHeight() - statusBarHeight_) / 2.0f,
                Direction::Center, Direction::Center);
        }
    }
    // Map/Related/People draw themselves via Node tree

    // Model download / loading progress
    if (provider_.isEmbedderInitializing()) {
        pushStyle();
        float leftW = effectiveLeftPaneWidth();
        float rightW = effectiveRightPaneWidth();
        float contentW = getWindowWidth() - leftW - rightW;
        float centerX = leftW + contentW * 0.5f;
        float centerY = getWindowHeight() * 0.5f;

        setColor(0.6f, 0.6f, 0.65f);
        fontSmall_.drawString(provider_.getEmbedderStatus(),
            centerX, centerY - 20, Direction::Center, Direction::Center);

        popStyle();
    }

    // Drag badge (drawn on top of everything)
    if (isDraggingToCollection_ && !dragPhotoIds_.empty()) {
        pushStyle();
        Vec2 mouse = getMousePos();
        string badge = to_string(dragPhotoIds_.size()) + " photo" +
            (dragPhotoIds_.size() > 1 ? "s" : "");
        float badgeW = fontSmall_.getWidth(badge) + 16;
        float badgeH = 20;
        float bx = mouse.x + 12;
        float by = mouse.y - 10;

        setColor(0.2f, 0.4f, 0.7f, 0.9f);
        fill();
        drawRect(bx, by, badgeW, badgeH);

        setColor(1, 1, 1);
        fontSmall_.drawString(badge, bx + 8, by + badgeH * 0.5f,
            Direction::Left, Direction::Center);
        popStyle();
    }

    // Status bar draws itself via Node tree (addChild in setup)
    statusBar_->setFps(getFrameRate());
    statusBar_->setRamGiB(StatusBar::measureRamGiB());
}

void tcApp::keyPressed(int key) {
    redraw(3);

    // ESC closes context menu first (if open)
    if (key == SAPP_KEYCODE_ESCAPE && contextMenu_) {
        closeContextMenu();
        return;
    }

    auto singleView = viewManager_->singleView();
    auto peopleView = viewManager_->peopleView();
    auto g = grid();

    if (viewMode() == ViewMode::Single) {
        singleView->handleKey(key);

        if (key == SAPP_KEYCODE_ESCAPE) {
            // ESC: go back to previous view
            // (Developed thumbnail is generated in SingleView::endView.)
            // showDevelop_ persists — layout derivation keeps the develop
            // panel Single-only, and it restores on the next Single entry.
            viewManager_->goBack();
            auto active = viewManager_->activeView();
            if (active == ViewMode::Grid || active == ViewMode::People) {
                if (metadataPanel_) {
                    metadataPanel_->clearViewInfo();
                    updateMetadataPanel();
                }
            }
            applyModeLayout();
        }

        if ((key == 'O' || key == 'o') && viewManager_->previousView() == ViewMode::People) {
            // O: go back to People view (with state restore)
            viewManager_->goBack();
            if (metadataPanel_) {
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
            }
            applyModeLayout();
            return;
        }

        if (key == 'V' || key == 'v') {
            string photoId = singleView->currentPhotoId();
            if (!photoId.empty() && singleView->hasEmbedding()) {
                viewManager_->switchTo(ViewMode::Grid);  // exit single first
                // Now enter related
                viewManager_->relatedView()->setCenter(photoId, provider_);
                viewManager_->switchTo(ViewMode::Related);
                if (metadataPanel_) {
                    auto* entry = provider_.getPhoto(photoId);
                    metadataPanel_->setPhoto(entry);
                    if (entry) metadataPanel_->setStyleProfileStatus(
                        viewManager_->singleView()->hasProfileFor(entry->camera, entry->creativeStyle));
                    metadataPanel_->clearViewInfo();
                    metadataPanel_->clearThumbnail();
                }
                applyModeLayout();
            }
        }

        if (key == 'D' || key == 'd') {
            // Toggle develop vs metadata panel (visibility derived in updateLayout)
            showDevelop_ = !showDevelop_;
            if (showDevelop_ && developPanel_) {
                developPanel_->setNrEnabled(singleView->isRawImage());
                // Restore slider values from current photo
                string photoId = singleView->currentPhotoId();
                auto* entry = provider_.getPhoto(photoId);
                if (entry) {
                    float temp = (entry->devTemperature > 0) ? entry->devTemperature
                                 : (entry->asShotTemp > 0) ? entry->asShotTemp : 5500.0f;
                    developPanel_->setAsShotDefaults(entry->asShotTemp, entry->asShotTint);
                    developPanel_->setValues(entry->devExposure, temp,
                                             entry->devTint,
                                             entry->devContrast, entry->devHighlights,
                                             entry->devShadows, entry->devWhites,
                                             entry->devBlacks,
                                             entry->devVibrance, entry->devSaturation,
                                             entry->chromaDenoise, entry->lumaDenoise);
                }
            }
            updateLayout();
        }

        if (key == 'E' || key == 'e') {
            singleView->doExport();
        }

        if ((key == 'R' || key == 'r') && singleView->hasFbo() && !singleView->isVideo()) {
            // Enter crop mode. switchTo suspends Single (keeps its FBO alive);
            // enterCrop re-acquires everything it borrows for this session.
            auto cv = viewManager_->cropView();
            viewManager_->switchTo(ViewMode::Crop);
            if (!cv->enterCrop(singleView)) {
                // Source FBO not ready — back out of crop mode
                viewManager_->switchTo(ViewMode::Single);
            }
            applyModeLayout();
        }

        // Update metadata panel with current state
        singleView->updateMetadata();
    } else if (viewMode() == ViewMode::Crop) {
        auto cv = viewManager_->cropView();
        if (key == SAPP_KEYCODE_ENTER || key == SAPP_KEYCODE_KP_ENTER) {
            cv->commitCrop();
            cv->doneEvent.notify();
        } else if (key == SAPP_KEYCODE_ESCAPE) {
            if (!cv->hasChanges() ||
                confirmDialog("Discard Crop", "Discard crop changes?")) {
                cv->cancelCrop();
                cv->doneEvent.notify();
            }
        } else if ((key == 'Z' || key == 'z') && cmdDown_) {
            cv->undo();
        }
    } else if (viewMode() == ViewMode::People) {
        if (key == SAPP_KEYCODE_ESCAPE) {
            if (!peopleView->hasSelection() && !peopleView->isNameEditing()) {
                viewManager_->switchTo(ViewMode::Grid);
                if (metadataPanel_) {
                    metadataPanel_->clearViewInfo();
                    metadataPanel_->clearThumbnail();
                    updateMetadataPanel();
                }
                applyModeLayout();
            }
        }
    } else if (viewMode() == ViewMode::Map) {
        auto mapView = viewManager_->mapView();
        if (mapView->isSearchFocused()) {
            // While search bar is focused, only ESC blurs it;
            // all other keys go to IME (don't process map shortcuts)
            if (key == SAPP_KEYCODE_ESCAPE) {
                mapView->blurSearch();
            }
            redraw();
            return;
        }
        if (key == SAPP_KEYCODE_ESCAPE) {
            if (mapView->hasProvisionalPins()) {
                int n = (int)mapView->provisionalPinCount();
                string msg = format("{}件の仮タグを破棄しますか？", n);
                if (confirmDialog("仮タグ破棄", msg)) {
                    mapView->clearProvisionalPins();
                }
            } else if (mapView->hasGpxTracks()) {
                mapView->clearGpxTracks();
            }
            // else: do nothing (G key to go back to grid)
        } else if (key == SAPP_KEYCODE_ENTER || key == SAPP_KEYCODE_KP_ENTER) {
            if (mapView->hasProvisionalPins()) {
                int n = (int)mapView->provisionalPinCount();
                string msg = format("{}件の仮タグを確定しますか？", n);
                if (confirmDialog("仮タグ確定", msg)) {
                    mapView->confirmAllPins();
                }
            }
        } else if (key == 'A' || key == 'a') {
            mapView->runAutoGeotag();
        } else if (key == SAPP_KEYCODE_BACKSPACE || key == SAPP_KEYCODE_DELETE) {
            // Collect selected photos that have GPS
            auto allSelected = mapView->selectedPhotoIds();
            vector<string> gpsIds;
            for (auto& id : allSelected) {
                auto* e = provider_.getPhoto(id);
                if (e && e->hasGps() && !e->isText()) gpsIds.push_back(id);
            }
            if (!gpsIds.empty()) {
                int n = (int)gpsIds.size();
                string msg = n == 1
                    ? "Remove geotag from the selected photo?"
                    : format("Remove geotag from {} photos?", n);
                confirmDialogAsync("Remove Geotag", msg,
                    [this, gpsIds](bool yes) {
                        if (yes) {
                            auto mv = viewManager_->mapView();
                            for (auto& id : gpsIds) {
                                mv->removeGeotag(id, provider_);
                            }
                            redraw();
                        }
                    });
            }
        }
    } else if (viewMode() == ViewMode::Grid) {
        // Grid mode: if search bar is active, only handle ESC
        if (searchBar_ && searchBar_->isActive()) {
            if (key == SAPP_KEYCODE_ESCAPE) {
                searchBar_->deactivate();
            }
            redraw();
            return;
        }

        // Grid mode keys
        if (key == SAPP_KEYCODE_BACKSPACE || key == SAPP_KEYCODE_DELETE) {
            deleteSelectedPhotos();
        } else if (key == SAPP_KEYCODE_ESCAPE) {
            if (searchBar_ && !searchBar_->getQuery().empty()) {
                searchBar_->clear();
                g->clearClipResults();
                g->clearFilterPhotoIds();
                g->populate(provider_);
            } else if (g->hasSelection()) {
                g->clearSelection();
                updateMetadataPanel();
            } else if (g->hasFilterPhotoIds()) {
                g->clearFilterPhotoIds();
                g->populate(provider_);
            }
        } else if (key == SAPP_KEYCODE_SLASH) {
            if (searchBar_) searchBar_->activate();
        } else if (key == 'A' || key == 'a') {
            if (cmdDown_) {
                if (shiftDown_) {
                    g->clearSelection();
                } else {
                    g->selectAll();
                }
                updateMetadataPanel();
            }
        } else if (key == 'V' || key == 'v') {
            if (g->getSelectionCount() == 1) {
                auto ids = g->getSelectedIds();
                auto* sel = ids.empty() ? nullptr : provider_.getPhoto(ids[0]);
                // Related view centres on photos only (memos have text embeddings)
                if (sel && !sel->isText() && provider_.getCachedEmbedding(ids[0])) {
                    viewManager_->relatedView()->setCenter(ids[0], provider_);
                    viewManager_->switchTo(ViewMode::Related);
                    if (metadataPanel_) {
                        auto* entry = provider_.getPhoto(ids[0]);
                        metadataPanel_->setPhoto(entry);
                        if (entry) metadataPanel_->setStyleProfileStatus(
                            viewManager_->singleView()->hasProfileFor(entry->camera, entry->creativeStyle));
                        metadataPanel_->clearViewInfo();
                        metadataPanel_->clearThumbnail();
                    }
                    applyModeLayout();
                }
            }
        } else if (key == 'N' || key == 'n') {
            // N: show / hide memo (note) cards in the grid
            g->setShowText(!g->isShowText());
            g->populate(provider_);
            logNotice() << "[Grid] Memo cards " << (g->isShowText() ? "shown" : "hidden");
        } else if (key == 'D' || key == 'd') {
            // D key: open selected photo in single (develop) view
            if (g->getSelectionCount() == 1) {
                auto ids = g->getSelectedIds();
                auto* sel = ids.empty() ? nullptr : provider_.getPhoto(ids[0]);
                if (sel && !sel->isText()) {
                    for (int i = 0; i < (int)g->getPhotoIdCount(); i++) {
                        if (g->getPhotoId(i) == ids[0]) {
                            g->clearSelection();
                            viewManager_->showFullImage(i);
                            applyModeLayout();
                            break;
                        }
                    }
                }
            }
        }
    }
    // Map/Related: no mode-specific keys (just G to go back, handled below)

    // Track modifier key state (must run before any early return)
    if (key == SAPP_KEYCODE_LEFT_SUPER || key == SAPP_KEYCODE_RIGHT_SUPER) {
        cmdDown_ = true;
    }
    if (key == SAPP_KEYCODE_LEFT_SHIFT || key == SAPP_KEYCODE_RIGHT_SHIFT) {
        shiftDown_ = true;
    }

    // Mode-independent keys (skip in Crop mode — it handles its own keys)
    if (viewMode() == ViewMode::Crop) {
        redraw();
        return;
    }
    if (key == 'G' || key == 'g') {
        if (viewMode() != ViewMode::Grid) {
            viewManager_->switchTo(ViewMode::Grid);
            if (metadataPanel_) {
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
                updateMetadataPanel();
            }
            applyModeLayout();
        }
    }
    if (key == 'O' || key == 'o') {
        if (viewMode() == ViewMode::People) {
            viewManager_->switchTo(ViewMode::Grid);
            if (metadataPanel_) {
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
                updateMetadataPanel();
            }
            applyModeLayout();
        } else if (viewMode() == ViewMode::Grid) {
            if (!peopleView->hasState()) {
                peopleView->populate(provider_);
            }
            viewManager_->switchTo(ViewMode::People);
            if (metadataPanel_) {
                metadataPanel_->setPhoto(nullptr);
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
            }
            applyModeLayout();
        }
    }
    if (key == 'M' || key == 'm') {
        if (viewMode() == ViewMode::Single || viewMode() == ViewMode::Grid ||
            viewMode() == ViewMode::Related || viewMode() == ViewMode::People) {
            // Capture current photo before switching away from SingleView
            string focusPhotoId;
            if (viewMode() == ViewMode::Single) {
                focusPhotoId = singleView->currentPhotoId();
            }

            // Switch to map from any view
            viewManager_->switchTo(ViewMode::Grid);  // clean up current view first

            // Populate map pins from current photo list
            auto mapView = viewManager_->mapView();
            vector<string> ids;
            vector<PhotoEntry> photos;
            for (size_t i = 0; i < g->getPhotoIdCount(); i++) {
                const string& id = g->getPhotoId((int)i);
                auto* e = provider_.getPhoto(id);
                if (e && e->isText() && !e->hasGps()) continue;   // nothing to place on a map
                ids.push_back(id);
                if (e) photos.push_back(*e);
                else photos.push_back(PhotoEntry{});
            }
            // GPS memos the grid does not already carry (hidden cards, filters)
            {
                unordered_set<string> inGrid(ids.begin(), ids.end());
                for (auto& [tid, te] : provider_.photos()) {
                    if (te.isText() && te.hasGps() && te.deletedAt == 0 && !inGrid.count(tid)) {
                        ids.push_back(tid);
                        photos.push_back(te);
                    }
                }
            }
            mapView->setPhotos(photos, ids, provider_);

            // Determine which photo to center on
            if (focusPhotoId.empty()) {
                auto selectedIds = g->getSelectedIds();
                if (!selectedIds.empty()) focusPhotoId = selectedIds[0];
            }

            if (!focusPhotoId.empty()) {
                mapView->setStripSelection(focusPhotoId);
            }

            viewManager_->switchTo(ViewMode::Map);

            // Center on focus photo at zoom 14, or fit all bounds
            // (e.g. the focus is a memo without GPS)
            if (focusPhotoId.empty() || !mapView->centerOnPhoto(focusPhotoId)) {
                mapView->fitBounds();
            }

            if (metadataPanel_) {
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
            }
            applyModeLayout();
        }
    }
    if ((key == 'F' || key == 'f') && cmdDown_) {
        if (viewMode() == ViewMode::Grid && searchBar_) {
            searchBar_->activate();
        }
    } else if (key == 'F' || key == 'f') {
        relinkMissingPhotos();
    }
    if (key == 'T' || key == 't') {
        showSidebar_ = !showSidebar_;
        float from = leftPaneWidth_;
        float to = showSidebar_ ? sidebarWidth_ : 0;
        leftTween_.from(from).to(to).duration(0.2f).ease(EaseType::Cubic, EaseMode::Out).start();
    }

    redraw();
}

void tcApp::keyReleased(int key) {
    if (key == SAPP_KEYCODE_LEFT_SUPER || key == SAPP_KEYCODE_RIGHT_SUPER) {
        cmdDown_ = false;
    }
    if (key == SAPP_KEYCODE_LEFT_SHIFT || key == SAPP_KEYCODE_RIGHT_SHIFT) {
        shiftDown_ = false;
    }
    redraw();
}

void tcApp::mousePressed(Vec2 pos, int button) {
    // Record right-click position for context menu placement
    if (button == 1) {
        lastRightClickPos_ = pos;
    }

    if (viewMode() == ViewMode::Map || viewMode() == ViewMode::Related ||
        viewMode() == ViewMode::People || viewMode() == ViewMode::Single ||
        viewMode() == ViewMode::Crop) return;

    // Record drag start for potential collection drag
    if (button == 0) {
        dragStartPos_ = pos;
    }
}

void tcApp::showContextMenu(ContextMenu::Ptr menu) {
    closeContextMenu();

    // Full-screen overlay to catch outside clicks
    menuOverlay_ = make_shared<MenuOverlay>();
    menuOverlay_->setSize(getWindowWidth(), getWindowHeight());
    menuOverlay_->onClick = [this]() { closeContextMenu(); };
    addChild(menuOverlay_);

    // Position and add menu (last child = z-order frontmost)
    menu->setPos(lastRightClickPos_.x, lastRightClickPos_.y);
    addChild(menu);
    menu->finalizeLayout();
    menu->onClose = [this]() { closeContextMenu(); };
    contextMenu_ = menu;
    redraw();
}

void tcApp::closeContextMenu() {
    if (contextMenu_) {
        contextMenu_->destroy();  // deferred removal (safe during event/draw)
        contextMenu_ = nullptr;
    }
    if (menuOverlay_) {
        menuOverlay_->destroy();
        menuOverlay_ = nullptr;
    }
    redraw();
}

void tcApp::mouseReleased(Vec2 pos, int button) {
    if (button == 0 && isDraggingToCollection_) {
        isDraggingToCollection_ = false;

        // Check if dropped on a collection
        if (collectionTree_ && collectionTree_->getActive()) {
            Vec2 localPos = pos - Vec2(collectionTree_->getX(), collectionTree_->getY());
            int dropId = collectionTree_->getDropTargetId(localPos);
            if (dropId > 0 && !dragPhotoIds_.empty()) {
                provider_.addToCollection(dropId, dragPhotoIds_);
                collectionTree_->buildTree(provider_.getCollections());
                logNotice() << "[Drag] Added " << dragPhotoIds_.size()
                            << " photos to collection " << dropId;
            }
        }
        collectionTree_->clearDropHighlight();
        dragPhotoIds_.clear();
        redraw();
        return;
    }

    if (button == 0) {
        redraw();
    }
}

void tcApp::mouseMoved(Vec2 pos) {
    if (viewMode() == ViewMode::Crop) {
        viewManager_->cropView()->updateHoverCursor(pos);
    }
}

void tcApp::mouseDragged(Vec2 pos, int button) {
    if (viewMode() == ViewMode::Map || viewMode() == ViewMode::Related ||
        viewMode() == ViewMode::People || viewMode() == ViewMode::Single ||
        viewMode() == ViewMode::Crop) return;

    if (button != 0) return;

    // Start drag if threshold exceeded and we have selected photos
    if (!isDraggingToCollection_) {
        float dist = (pos - dragStartPos_).length();
        if (dist > dragThreshold_ && grid() && grid()->hasSelection()) {
            isDraggingToCollection_ = true;
            dragPhotoIds_ = grid()->getSelectedIds();
        }
    }

    // Update drop target highlight
    if (isDraggingToCollection_ && collectionTree_ && collectionTree_->getActive()) {
        Vec2 localPos = pos - Vec2(collectionTree_->getX(), collectionTree_->getY());
        int dropId = collectionTree_->getDropTargetId(localPos);
        collectionTree_->setDropHighlight(dropId);
        redraw();
    }
}

void tcApp::mouseScrolled(Vec2 delta) {
    redraw();
}

void tcApp::windowResized(int width, int height) {
    (void)width; (void)height;
    updateLayout();
    redraw();
}

void tcApp::filesDropped(const vector<fs::path>& paths) {
    if (paths.empty()) return;
    vector<string> files;
    for (const auto& p : paths) files.push_back(p.string());

    bool added = false;
    vector<string> filesToImport;
    vector<string> gpxFiles;

    for (const auto& f : files) {
        if (fs::is_directory(f)) {
            provider_.scanFolder(f);
            added = true;
        } else if (fs::path(f).extension() == ".gpx") {
            gpxFiles.push_back(f);
        } else if (provider_.isSupportedFile(f)) {
            filesToImport.push_back(f);
        }
    }

    // Handle GPX files → map view
    if (!gpxFiles.empty()) {
        auto mapView = viewManager_->mapView();
        for (auto& gf : gpxFiles) {
            mapView->loadGpx(gf);
        }
        // Switch to map mode if not already there
        if (viewMode() != ViewMode::Map) {
            auto g = grid();
            vector<string> ids;
            vector<PhotoEntry> photos;
            for (size_t i = 0; i < g->getPhotoIdCount(); i++) {
                const string& id = g->getPhotoId((int)i);
                auto* e = provider_.getPhoto(id);
                if (e && e->isText() && !e->hasGps()) continue;   // nothing to place on a map
                ids.push_back(id);
                if (e) photos.push_back(*e);
                else photos.push_back(PhotoEntry{});
            }
            // GPS memos the grid does not already carry (hidden cards, filters)
            {
                unordered_set<string> inGrid(ids.begin(), ids.end());
                for (auto& [tid, te] : provider_.photos()) {
                    if (te.isText() && te.hasGps() && te.deletedAt == 0 && !inGrid.count(tid)) {
                        ids.push_back(tid);
                        photos.push_back(te);
                    }
                }
            }
            mapView->setPhotos(photos, ids, provider_);
            viewManager_->switchTo(ViewMode::Map);

            if (metadataPanel_) {
                metadataPanel_->clearViewInfo();
                metadataPanel_->clearThumbnail();
            }
            applyModeLayout();
        }
        mapView->fitGpxBounds();

        // Match photos against GPX timestamps → provisional pins
        int matchCount = mapView->countGpxMatches();
        if (matchCount > 0) {
            string msg = format("{}枚の写真に仮ピンを打ちますか？", matchCount);
            if (confirmDialog("GPX ジオタグ", msg)) {
                mapView->applyGpxGeotags();
                logNotice() << "[GPX] Created " << matchCount << " provisional pins";
            }
        }
        redraw();
    }

    if (!filesToImport.empty()) {
        provider_.importFiles(filesToImport);
        added = true;
    }

    if (added) {
        provider_.rebuildTextLinks();   // new photos may sit next to existing memos
        grid()->populate(provider_);
        rebuildFolderTree();
        redraw();
        enqueueLocalOnlyPhotos();

        provider_.queueAllMissingSP();
        provider_.queueAllMissingEmbeddings();
        provider_.queueAllMissingFaceDetections();
        provider_.queueAllMissingExifData();
    }
}

void tcApp::exit() {
    if (AppConfig::serverMode) {
        server_.stop();
    }

    if (viewManager_) viewManager_->shutdownAll();
    exportQueue_.stop();
    uploadQueue_.stop();
    if (syncThread_.joinable()) syncThread_.join();
    provider_.shutdown();
    provider_.processConsolidateResults();
    logNotice() << "TrussPhoto exiting";
}

void tcApp::enqueueLocalOnlyPhotos() {
    if (!catalogSettings_.hasServer()) return;

    auto localPhotos = provider_.getLocalOnlyPhotos();
    for (const auto& [id, path] : localPhotos) {
        uploadQueue_.enqueue(id, path);
    }
    if (!localPhotos.empty()) {
        logNotice() << "Enqueued " << localPhotos.size() << " photos for upload";
    }
}

int tcApp::generateServerDerivedData() {
    int queued = 0;

    // 1. Thumbnails via ExportQueue (CPU mode) for photos with none cached.
    // Snapshot copies: Crow threads may mutate photos_ concurrently.
    for (auto& [entry, thumbPath] : provider_.copyEntriesNeedingThumbs()) {
        ExportJobRequest req;
        req.type = ExportJobType::Thumbnail;
        req.photoId = entry.id;
        req.outPath = thumbPath;
        req.settings.maxEdge = THUMBNAIL_MAX_SIZE;
        req.settings.quality = THUMBNAIL_JPEG_QUALITY;
        req.entry = entry;
        req.spPath = entry.localSmartPreviewPath;
        req.rawPath = entry.localPath;
        req.lensCorrectionParams = entry.lensCorrectionParams;
        exportQueue_.enqueueThumbnail(req);
        queued++;
    }

    // 2. Smart previews for photos with none (background SP pipeline).
    queued += provider_.queueAllMissingSP();

    if (queued > 0) {
        logNotice() << "[Server] Generating derived data for " << queued << " items";
    }
    return queued;
}

void tcApp::configureServer(const string& url, const string& key) {
    catalogSettings_.serverUrl = url;
    if (!key.empty()) {
        catalogSettings_.apiKey = key;
    }
    catalogSettings_.save();

    provider_.setServerUrl(url);
    provider_.setApiKey(catalogSettings_.apiKey);
    provider_.resetServerCheck();

    if (catalogSettings_.hasServer()) {
        uploadQueue_.setServerUrl(url);
        uploadQueue_.setApiKey(catalogSettings_.apiKey);
        uploadQueue_.start();
        needsServerSync_ = true;
        logNotice() << "Server configured: " << url;
    } else {
        uploadQueue_.stop();
        logNotice() << "Server disabled, running in local-only mode";
    }
}

void tcApp::repairLibrary() {
    int missing = provider_.validateLibrary();
    int added = provider_.scanLibraryFolder();
    int styles = provider_.refreshCreativeStyles();
    logNotice() << "[Repair] Missing: " << missing << ", Added: " << added << ", Styles: " << styles;
    if (missing > 0 || added > 0) {
        grid()->populate(provider_);
        rebuildFolderTree();
        redraw();
    }
    if (catalogSettings_.hasServer() && !syncInProgress_) {
        needsServerSync_ = true;
    }
}

void tcApp::relinkMissingPhotos() {
    auto singleView = viewManager_->singleView();
    if (viewMode() == ViewMode::Single && singleView->selectedIndex() >= 0) {
        string photoId = singleView->currentPhotoId();
        auto* photo = provider_.getPhoto(photoId);
        if (!photo) return;

        auto result = loadDialog(
            "Find " + photo->filename,
            "Locate: " + photo->filename);

        if (!result.success) return;

        fs::path p(result.filePath);
        string fname = p.filename().string();
        uintmax_t fsize = fs::file_size(p);
        string newId = fname + "_" + to_string(fsize);

        if (newId != photoId) {
            logWarning() << "[Relink] Mismatch: expected " << photoId << ", got " << newId;
            return;
        }

        provider_.relinkPhoto(photoId, result.filePath);
        viewManager_->showFullImage(singleView->selectedIndex());
        applyModeLayout();
    } else {
        provider_.validateLibrary();

        auto result = loadDialog(
            "Find Missing Photos",
            "Select folder to search for missing files",
            "", true);

        if (!result.success) return;

        int relinked = provider_.relinkFromFolder(result.filePath);
        logNotice() << "[Relink] Relinked " << relinked << " photos";

        if (relinked > 0) {
            grid()->populate(provider_);
            rebuildFolderTree();
            redraw();
        }
    }
}

void tcApp::consolidateLibrary() {
    if (provider_.isConsolidateRunning()) {
        logWarning() << "[Consolidate] Already running";
        return;
    }
    bool ok = confirmDialog("Consolidate Library",
        "Reorganize all files into date-based folders (YYYY/MM/DD)?\n"
        "This will move files within the library folder.");
    if (ok) {
        provider_.consolidateLibrary();
    }
}

void tcApp::deleteSelectedPhotos() {
    auto g = grid();
    if (!g || !g->hasSelection()) return;

    deleteWithConfirm(g->getSelectedIds());
}

// Photos are deleted from disk; memos are only removed from the catalog
// (their Obsidian notes are never touched).
void tcApp::deleteWithConfirm(const vector<string>& ids) {
    if (ids.empty()) return;
    int memos = 0;
    for (const auto& id : ids) {
        if (auto* e = provider_.getPhoto(id); e && e->isText()) memos++;
    }
    int media = (int)ids.size() - memos;
    string msg;
    if (media == 0) {
        msg = format("Remove {} memo{} from the catalog?\nThe Obsidian note{} will be kept.",
            memos, memos > 1 ? "s" : "", memos > 1 ? "s" : "");
    } else {
        msg = format("Delete {} photo{}?\nThis will permanently remove the file{} from disk.",
            media, media > 1 ? "s" : "", media > 1 ? "s" : "");
        if (memos > 0) {
            msg += format("\n{} memo{} will be removed from the catalog (notes are kept).",
                memos, memos > 1 ? "s" : "");
        }
    }
    if (!confirmDialog(media == 0 ? "Remove Memos" : "Delete Photos", msg)) return;

    int deleted = provider_.deletePhotos(ids);
    logNotice() << "[Delete] Removed " << deleted << " entries";
    provider_.rebuildTextLinks();
    if (auto g = grid()) g->populate(provider_);
    rebuildFolderTree();
    redraw();
}

void tcApp::updateLayout() {
    float w = getWindowWidth();
    float h = getWindowHeight() - statusBarHeight_;

    // Status bar at bottom
    if (statusBar_) {
        statusBar_->setRect(0, h, w, statusBarHeight_);
    }

    // SearchBar — only in grid mode
    bool inGrid = viewMode() == ViewMode::Grid;
    float searchH = inGrid ? searchBarHeight_ : 0;
    if (searchBar_) {
        searchBar_->setActive(inGrid);
        if (inGrid) {
            searchBar_->setRect(0, 0, w, searchBarHeight_);
        }
    }

    float contentY = searchH;
    float contentH = h - searchH;

    // Pane widths derived from mode + animated user-toggle values:
    // left pane only exists in Grid, Crop hides the right pane entirely.
    bool inSingle = viewMode() == ViewMode::Single;
    bool leftInGrid = inGrid && (folderTree_ || collectionTree_);
    float leftW = leftInGrid ? effectiveLeftPaneWidth() : 0;
    float rightW = effectiveRightPaneWidth();

    // Center content
    float contentX = leftW;
    float contentW = w - leftW - rightW;

    // Sidebar tabs + tree panels
    float tabH = 28.0f;
    if (sidebarTabs_) {
        bool leftActive = leftInGrid && leftPaneWidth_ > 0;
        sidebarTabs_->setActive(leftActive);
        if (leftActive) {
            sidebarTabs_->setRect(leftW - sidebarWidth_, contentY, sidebarWidth_, tabH);
        }
    }
    if (folderTree_) {
        bool leftActive = leftInGrid && leftPaneWidth_ > 0 && sidebarTab_ == 0;
        folderTree_->setActive(leftActive);
        if (leftActive) {
            folderTree_->setRect(leftW - sidebarWidth_, contentY + tabH, sidebarWidth_, contentH - tabH);
        }
    }
    if (collectionTree_) {
        bool leftActive = leftInGrid && leftPaneWidth_ > 0 && sidebarTab_ == 1;
        collectionTree_->setActive(leftActive);
        if (leftActive) {
            collectionTree_->setRect(leftW - sidebarWidth_, contentY + tabH, sidebarWidth_, contentH - tabH);
        }
    }

    // ViewManager gets the content area
    if (viewManager_) {
        viewManager_->setRect(contentX, contentY, contentW, contentH);
        viewManager_->layoutViews();
    }

    // Right-pane panels, derived: develop panel only in Single with
    // showDevelop_, metadata panel otherwise (exclusive pair). Crop has
    // rightW == 0 so both deactivate.
    bool devActive = rightW > 0 && inSingle && showDevelop_;
    bool metaActive = rightW > 0 && !devActive;
    if (metadataPanel_) {
        metadataPanel_->setActive(metaActive);
        if (metaActive) {
            metadataPanel_->setRect(w - rightW, contentY, metadataWidth_, contentH);
        }
    }
    if (developPanel_) {
        developPanel_->setActive(devActive);
        if (devActive) {
            developPanel_->setRect(w - rightW, contentY, metadataWidth_, contentH);
        }
    }

    // Left toggle
    if (leftToggle_) {
        if (inGrid) {
            leftToggle_->setActive(true);
            leftToggle_->direction = showSidebar_ ? PaneToggle::Left : PaneToggle::Right;
            leftToggle_->setRect(leftW - 12, contentY + contentH / 2 - 15, 12, 30);
            if (leftToggle_->getX() < 0) leftToggle_->setPos(0, leftToggle_->getY());
        } else {
            leftToggle_->setActive(false);
        }
    }

    // Right toggle
    if (rightToggle_) {
        rightToggle_->setActive(true);
        rightToggle_->direction = showMetadata_ ? PaneToggle::Right : PaneToggle::Left;
        float toggleX = w - rightW;
        if (toggleX > w - 12) toggleX = w - 12;
        rightToggle_->setRect(toggleX, contentY + contentH / 2 - 15, 12, 30);
    }
}

// Run after every mode transition. Pane widths are never forced by
// transitions — updateLayout() derives effective widths from the mode —
// so this only needs to settle animations and mode-dependent chrome.
void tcApp::applyModeLayout() {
    // Mode changes are instant: snap any in-flight pane animation to its
    // target (the complete listener applies the final width).
    if (leftTween_.isPlaying()) leftTween_.finish();
    if (rightTween_.isPlaying()) rightTween_.finish();

    if (viewMode() != ViewMode::Grid && searchBar_ && searchBar_->isActive()) {
        searchBar_->deactivate();
    }
    updateLayout();
    redraw();
}

void tcApp::rebuildFolderTree() {
    if (!folderTree_) return;
    auto folders = provider_.buildFolderList();
    folderTree_->buildTree(folders, provider_.getRawStoragePath());
    redraw();
}

void tcApp::updateMetadataPanel() {
    if (!metadataPanel_) return;

    if (viewMode() == ViewMode::Single) {
        auto sv = viewManager_->singleView();
        if (sv && sv->selectedIndex() >= 0) {
            sv->updateMetadata();
        }
    } else if (viewMode() == ViewMode::Grid) {
        auto g = grid();
        if (g && g->hasSelection()) {
            auto ids = g->getSelectedIds();
            if (!ids.empty()) {
                auto* e = provider_.getPhoto(ids[0]);
                metadataPanel_->setPhoto(e);
                if (e) metadataPanel_->setStyleProfileStatus(
                    viewManager_->singleView()->hasProfileFor(e->camera, e->creativeStyle));
            }
        } else {
            metadataPanel_->setPhoto(nullptr);
        }
    } else {
        metadataPanel_->setPhoto(nullptr);
    }
    redraw();
}

void tcApp::runTextSearch(PhotoGrid::Ptr g, const string& query) {
    if (!g) return;

    if (query.empty()) {
        g->clearClipResults();
        g->clearTextMatchIds();
        g->setTextFilter("");
        g->populate(provider_);
        return;
    }

    if (provider_.isTextEncoderReady()) {
        auto results = provider_.searchByText(query);

        auto textMatches = provider_.searchByTextFields(query);
        int textCount = 0;
        if (!textMatches.empty()) {
            float boostScore = results.empty() ? 1.0f : results.front().score + 0.01f;
            // Text hits lead the results in grid order (newest first), so a memo
            // card lands next to the photo it describes — even when that photo
            // is also a CLIP hit (it moves up out of the CLIP ranking).
            vector<string> prefix;
            unordered_set<string> inPrefix;
            for (const auto& id : textMatches) {
                if (inPrefix.insert(id).second) prefix.push_back(id);
            }
            results.erase(remove_if(results.begin(), results.end(),
                              [&](const PhotoProvider::SearchResult& r) { return inPrefix.count(r.photoId) > 0; }),
                          results.end());
            auto key = [this](const string& id) -> string {
                auto* e = provider_.getPhoto(id);
                if (!e) return "";
                return e->isText() ? provider_.textSortKey(*e) : e->dateTimeOriginal;
            };
            stable_sort(prefix.begin(), prefix.end(),
                        [&](const string& a, const string& b) { return key(a) > key(b); });
            vector<PhotoProvider::SearchResult> head;
            for (const auto& id : prefix) head.push_back({id, boostScore});
            results.insert(results.begin(), head.begin(), head.end());
            textCount = (int)prefix.size();
        }

        g->clearClipResults();
        g->setTextFilter("");
        g->setTextMatchIds(unordered_set<string>(textMatches.begin(), textMatches.end()));
        g->setClipResults(results);
        g->populate(provider_);
        logNotice() << "[Search] query=\"" << query
                    << "\" text=" << textCount
                    << " clip=" << results.size() - textCount;
    } else {
        g->clearClipResults();
        g->clearTextMatchIds();
        g->setTextFilter(query);
        g->populate(provider_);
    }
}

void tcApp::searchLocation(const string& location, const string& textQuery) {
    thread([this, location, textQuery]() {
        tcx::HttpClient client;
        client.addHeader("User-Agent", "TrussPhoto/1.0");
        client.setBaseUrl("");
        string url = string("https://nominatim.openstreetmap.org")
            + "/search?q=" + urlEncode(location)
            + "&format=json&limit=1";
        auto res = client.get(url);
        if (res.ok()) {
            auto j = nlohmann::json::parse(res.body, nullptr, false);
            if (j.is_array() && !j.empty()) {
                double south, north, west, east;

                if (j[0].contains("boundingbox") && j[0]["boundingbox"].is_array()
                    && j[0]["boundingbox"].size() == 4) {
                    auto& bb = j[0]["boundingbox"];
                    south = stod(bb[0].get<string>());
                    north = stod(bb[1].get<string>());
                    west  = stod(bb[2].get<string>());
                    east  = stod(bb[3].get<string>());
                } else {
                    // No bbox → use point ±0.05 degrees (~5km)
                    double lat = stod(j[0]["lat"].get<string>());
                    double lon = stod(j[0]["lon"].get<string>());
                    south = lat - 0.05;
                    north = lat + 0.05;
                    west  = lon - 0.05;
                    east  = lon + 0.05;
                }

                // Ensure minimum bbox span (~5km each direction)
                constexpr double MIN_SPAN = 0.05;
                double latCenter = (south + north) * 0.5;
                double lonCenter = (west + east) * 0.5;
                if (north - south < MIN_SPAN) {
                    south = latCenter - MIN_SPAN;
                    north = latCenter + MIN_SPAN;
                }
                if (east - west < MIN_SPAN) {
                    west = lonCenter - MIN_SPAN;
                    east = lonCenter + MIN_SPAN;
                }

                lock_guard<mutex> lock(geoMutex_);
                geoResult_ = {true, south, north, west, east, textQuery};
            }
        }
    }).detach();
}
