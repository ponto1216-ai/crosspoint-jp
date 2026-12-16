#pragma once

#include <HalStorage.h>
#include <WebServer.h>
#include <WebSocketsServer.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "sync/SnapshotExchange.h"
#include "sync/SnapshotUpload.h"

// Structure to hold file information
struct FileInfo {
  static constexpr size_t NAME_BUFFER_SIZE = 500;
  char name[NAME_BUFFER_SIZE] = {0};
  size_t size = 0;
  bool isEpub = false;
  bool isDirectory = false;
};

class CrossPointWebServer {
 public:
  struct WsUploadStatus {
    bool inProgress = false;
    size_t received = 0;
    size_t total = 0;
    std::string filename;
    std::string lastCompleteName;
    size_t lastCompleteSize = 0;
    unsigned long lastCompleteAt = 0;
  };

  // Used by POST upload handler
  struct UploadState {
    FsFile file;
    String fileName;
    String path = "/";
    size_t size = 0;
    bool success = false;
    String error = "";
    String errorCode = "";
    bool structuredResponse = false;

    // Upload write buffer - batches small writes into larger SD card operations
    // 4KB is a good balance: large enough to reduce syscall overhead, small enough
    // to keep individual write times short and avoid watchdog issues
    static constexpr size_t UPLOAD_BUFFER_SIZE = 4096;  // 4KB buffer
    std::vector<uint8_t> buffer;
    size_t bufferPos = 0;

    UploadState() { buffer.resize(UPLOAD_BUFFER_SIZE); }
  } upload;

  CrossPointWebServer();
  ~CrossPointWebServer();

  // Start the web server (call after WiFi is connected)
  void begin();

  // Stop the web server
  void stop();

  // Call this periodically to handle client requests
  void handleClient();

  // Check if server is running
  bool isRunning() const { return running; }

  WsUploadStatus getWsUploadStatus() const;

  // Polled on HTTP upload chunks. Only latch cancellation here; do not destroy the server in the callback.
  void setUploadCancelCheck(std::function<bool()> check) { uploadCancelCheck = std::move(check); }

  // Get the port number
  uint16_t getPort() const { return port; }

 private:
  std::unique_ptr<WebServer> server = nullptr;
  std::unique_ptr<WebSocketsServer> wsServer = nullptr;
  bool running = false;
  bool apMode = false;  // true when running in AP mode, false for STA mode
  uint16_t port = 80;
  uint16_t wsPort = 81;      // WebSocket port
  int discoverySocket = -1;  // UDP discovery, -1 when closed
  void openDiscoverySocket();
  void closeDiscoverySocket();
  void answerDiscovery() const;
  std::function<bool()> uploadCancelCheck;
  bool dropUploadIfCancelled() const;

  // WebSocket upload state
  void onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length);
  static void wsEventCallback(uint8_t num, WStype_t type, uint8_t* payload, size_t length);
  void abortWsUpload(const char* tag);

  // File scanning
  void scanFiles(const char* path, const std::function<void(const FileInfo&)>& callback) const;
  String formatFileSize(size_t bytes) const;
  bool isEpubFile(const String& filename) const;

  // Request handlers
  void handleRoot() const;
  void handleJszip() const;
  void handleAozoraEpubJs() const;
  void handleNotFound() const;
  void handleStatus() const;
  void handleFileList() const;
  void handleFileListData() const;
  void handleDownload() const;
  void handleUpload(UploadState& state) const;
  void handleUploadPost(UploadState& state) const;
  void handleCreateFolder() const;
  void handleRename() const;
  void handleMove() const;
  void handleDelete() const;

  yomuka::sync::SnapshotUpload syncUpload;
  size_t syncDiagnosticNeeded = 0, syncDiagnosticFree = 0, syncDiagnosticLargest = 0;
  bool getSyncBook(yomuka::sync::ExchangeBook& book) const;
  void handleSyncPage() const;
  void handleSyncBook() const;
  void handleSyncExport() const;
  void handleSyncUpload();
  void handleSyncUploadPost();

  // Settings handlers
  void handleSettingsPage() const;
  void handleGetSettings() const;
  void handlePostSettings();

  // Font management handlers
  void handleFontsPage() const;
  void handleFontList() const;
  void handleFontUploaded();
  void handleFontDelete();

  // Sleep image management handlers
  void handleSleepPage() const;
  void handleSleepImageList() const;
  void handleSleepThumbnail() const;
  void handleSleepDelete();
  void handleSleepOverlayList() const;
  void handleSleepOverlayThumbnail() const;
  void handleSleepOverlayDelete();

  // WiFi credential management (CJK)
  void handleWifiScan() const;
  void handleWifiSave() const;
  void handleWifiList() const;
  void handleWifiDelete() const;
};
