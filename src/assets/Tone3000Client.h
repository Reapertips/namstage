#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::assets {

enum class Tone3000Category : uint8_t {
  kAmp = 0,
  kPedal = 1,
  kIr = 2,
};

enum class Tone3000TargetKind : uint8_t {
  kAmpNam = 0,
  kCabAIr = 1,
  kCabBIr = 2,
  kSlotNam = 3,
  kNewRig = 4,
};

enum class Tone3000Stage : uint8_t {
  kIdle = 0,
  kWaitingBrowser = 1,
  kExchangingToken = 2,
  kDownloading = 3,
  kCompleted = 4,
  kError = 5,
};

enum class Tone3000BrowseSource : uint8_t {
  kTrending = 0,
  kFavorited = 1,
  kDownloaded = 2,
  kCreated = 3,
  kLatest = 4,
  kMostDownloaded = 5,
  kTopFavorited = 6,
  kHiddenGems = 7,
  kShuffle = 8,
};

enum class Tone3000GearFilter : uint8_t {
  kAll = 0,
  kAmp = 1,
  kAmpCab = 2,
  kPedal = 3,
  kIr = 4,
  kOutboard = 5,
  kSpaces = 6,
  kExperimental = 7,
};

struct Tone3000Endpoints {
  std::string authorize_url;
  std::string token_url;
  std::string api_base_url;
};

struct Tone3000HttpResponse {
  int status_code = 0;
  std::vector<uint8_t> body;
  std::string content_type;
  std::string final_url;
  std::string error;
};

struct Tone3000Request {
  Tone3000TargetKind target_kind = Tone3000TargetKind::kAmpNam;
  int32_t slot_uid = -1;
  Tone3000Category category = Tone3000Category::kAmp;
  std::filesystem::path download_dir;
  std::string client_id_override;
  Tone3000Endpoints endpoints_override;
  std::function<bool(const std::string& url)> open_browser_override;
  int timeout_sec = 300;
  bool use_catalog_url = false;
  Tone3000GearFilter catalog_gear = Tone3000GearFilter::kAll;
  bool open_embedded_webview = false;
  std::filesystem::path session_file;
};

struct Tone3000Status {
  Tone3000Stage stage = Tone3000Stage::kIdle;
  Tone3000TargetKind target_kind = Tone3000TargetKind::kAmpNam;
  int32_t slot_uid = -1;
  std::string tone_name;
  std::string creator;
  std::string tone_id;
  std::string saved_path;
  std::string error_message;
  float progress = 0.0f;
  uint64_t completion_seq = 0;
};

struct Tone3000AuthSession {
  std::string access_token;
  std::string refresh_token;
  int64_t expires_at_unix = 0;
  std::string username;
  std::string user_id;
  std::string avatar_url;

  bool is_authenticated() const noexcept { return !access_token.empty(); }
};

struct Tone3000ModelVariant {
  std::string id;
  std::string name;
  std::string model_url;
  std::string format;        // "nam", "ir"
  std::string architecture;  // "1", "2"
  std::string size;          // "standard", "lite", "feather", "nano"
  int64_t file_size = 0;
};

struct Tone3000ToneItem {
  std::string id;
  std::string title;
  std::string creator;
  std::string gear;    // "amp", "amp-cab", "pedal", "cab", "outboard", "space", "experimental"
  std::string format;  // "nam", "ir"
  std::string thumbnail_url;
  std::string local_thumbnail_path;
  std::string local_model_path;
  bool is_favorited = false;
  bool is_a2 = false;
  bool calibrated = false;
  bool verified = false;
  int models_count = 0;
  int downloads_count = 0;
  int favorites_count = 0;
  std::string make;
  std::string size;
  std::vector<std::string> tags;
  std::vector<Tone3000ModelVariant> models;
  std::string license;
};

struct Tone3000SearchFilters {
  std::string makes_csv;     // API &makes= (e.g. "Marshall", "Ampeg", "Mesa Boogie")
  std::string sizes_csv;     // API &sizes= (e.g. "lite" for A2 Lite)
  std::string architecture;  // API &architecture= ("", "1" for NAM A1, "2" for NAM A2)
  bool calibrated = false;   // API &calibrated=true

  bool empty() const noexcept {
    return makes_csv.empty() && sizes_csv.empty() && architecture.empty() && !calibrated;
  }
};

struct Tone3000BrowsePage {
  std::vector<Tone3000ToneItem> items;
  int page = 1;
  int page_size = 20;
  int total_count = 0;
  bool has_more = false;
  std::string error;
  int status_code = 0;
};

namespace detail {

bool platform_random_bytes(uint8_t* dst, size_t len);
bool platform_open_browser(const std::string& url);
bool platform_open_file(const std::string& file_path);
std::string platform_find_user_guide_pdf();
bool platform_copy_to_clipboard(const std::string& text);
std::string platform_detect_plugin_format();
void platform_bring_app_to_front();
bool platform_open_webview_modal(const std::string& url,
                                 const std::string& title,
                                 const std::string& callback_prefix,
                                 const std::function<void()>& on_user_closed = {});
void platform_close_webview_modal();
bool platform_transcode_image_to_png(const std::vector<uint8_t>& raw_bytes,
                                     std::vector<uint8_t>& out_png);
Tone3000HttpResponse platform_https_request(
    const std::string& method,
    const std::string& url,
    const std::string& bearer_token,
    const std::string& content_type,
    const std::string& body,
    const std::function<void(size_t received, int64_t total)>& on_progress,
    const std::atomic<bool>& cancel_flag);

}  // namespace detail

class Tone3000Client {
 public:
  Tone3000Client() = default;
  ~Tone3000Client();

  Tone3000Client(const Tone3000Client&) = delete;
  Tone3000Client& operator=(const Tone3000Client&) = delete;

  static std::string default_client_id();
  static bool is_configured();
  static Tone3000Endpoints default_endpoints();
  static std::string pkce_code_challenge_s256(const std::string& verifier);
  static std::string build_authorize_url(const std::string& base_url,
                                         const std::string& client_id,
                                         const std::string& redirect_uri,
                                         const std::string& code_challenge,
                                         const std::string& state,
                                         Tone3000Category category);
  static std::string build_login_authorize_url(const std::string& base_url,
                                               const std::string& client_id,
                                               const std::string& redirect_uri,
                                               const std::string& code_challenge,
                                               const std::string& state);
  static std::string build_catalog_url(const std::string& base_url,
                                       const std::string& client_id,
                                       const std::string& redirect_uri,
                                       const std::string& code_challenge,
                                       const std::string& state,
                                       Tone3000GearFilter gear);

  // Embedded sidebar browser API v1 & persistent session helpers
  static bool save_session(const std::filesystem::path& session_file,
                           const Tone3000AuthSession& session);
  static bool load_session(const std::filesystem::path& session_file,
                           Tone3000AuthSession& out_session);
  static void clear_session(const std::filesystem::path& session_file);

  static bool refresh_access_token(const Tone3000Endpoints& endpoints,
                                   const std::string& client_id,
                                   Tone3000AuthSession& session,
                                   std::string* out_error = nullptr,
                                   const std::atomic<bool>* cancel_flag = nullptr);

  static bool fetch_user_profile(const Tone3000Endpoints& endpoints,
                                 const std::string& access_token,
                                 Tone3000AuthSession& out_session,
                                 std::string* out_error = nullptr,
                                 const std::atomic<bool>* cancel_flag = nullptr);

  static Tone3000BrowsePage fetch_tones(const Tone3000Endpoints& endpoints,
                                        const std::string& access_token,
                                        Tone3000BrowseSource source,
                                        Tone3000GearFilter gear,
                                        const std::string& query = {},
                                        int page = 1,
                                        int page_size = 20,
                                        const std::atomic<bool>* cancel_flag = nullptr,
                                        const std::string& tags_csv = {},
                                        const std::string& format_filter = {},
                                        const Tone3000SearchFilters& extra_filters = {});

  static std::vector<Tone3000ModelVariant> fetch_tone_models(
      const Tone3000Endpoints& endpoints,
      const std::string& access_token,
      const std::string& tone_id,
      std::string* out_error = nullptr,
      const std::atomic<bool>* cancel_flag = nullptr);

  static bool set_tone_favorite(const Tone3000Endpoints& endpoints,
                                const std::string& access_token,
                                const std::string& tone_id,
                                bool favorite,
                                std::string* out_error = nullptr,
                                const std::atomic<bool>* cancel_flag = nullptr);

  static bool download_model_variant(const Tone3000Endpoints& endpoints,
                                     const std::string& access_token,
                                     const Tone3000ToneItem& tone,
                                     const Tone3000ModelVariant& variant,
                                     const std::filesystem::path& download_dir,
                                     std::filesystem::path& out_saved_path,
                                     std::string* out_error = nullptr,
                                     const std::function<void(float)>& on_progress = {},
                                     const std::atomic<bool>* cancel_flag = nullptr);

  static bool run_oauth_login(
      const Tone3000Endpoints& endpoints,
      const std::string& client_id,
      const std::filesystem::path& session_file,
      Tone3000AuthSession& out_session,
      std::string* out_error = nullptr,
      const std::atomic<bool>* cancel_flag = nullptr,
      bool use_webview = true,
      const std::function<bool(const std::string&)>& open_browser_override = {},
      int timeout_sec = 300);

  static bool download_thumbnail_to_cache(const std::string& thumbnail_url,
                                          const std::string& tone_id,
                                          const std::filesystem::path& cache_dir,
                                          std::filesystem::path& out_path,
                                          const std::atomic<bool>* cancel_flag = nullptr);

  bool start_select(const Tone3000Request& req, std::string* out_error = nullptr);
  void cancel();
  void clear_error_or_done();
  Tone3000Status status() const;

  std::function<void()> on_state_changed;

 private:
  void run_worker(Tone3000Request req, std::string client_id, Tone3000Endpoints endpoints);
  void set_status(const Tone3000Status& next);
  void update_progress(float progress);
  void notify_changed();

  mutable std::mutex status_mutex_;
  Tone3000Status status_{};
  uint64_t next_seq_ = 1;
  std::atomic<bool> cancel_flag_{false};
  std::thread worker_;
};

enum class ReleaseCheckStatus : uint8_t {
  kIdle = 0,
  kChecking = 1,
  kUpToDate = 2,
  kUpdateAvailable = 3,
  kError = 4,
};

struct ReleaseCheckSnapshot {
  ReleaseCheckStatus status = ReleaseCheckStatus::kIdle;
  std::string current_version;
  std::string latest_version;
  std::vector<std::string> release_notes;
  std::string info_url;
  std::string error_message;
  bool is_simulated = false;
  bool is_manual = false;

  bool update_available() const noexcept {
    return status == ReleaseCheckStatus::kUpdateAvailable && !latest_version.empty();
  }
};

class ReleaseChecker {
 public:
  static constexpr int64_t kAutoCheckIntervalSec = 5 * 60;

  ReleaseChecker();
  ~ReleaseChecker();

  ReleaseChecker(const ReleaseChecker&) = delete;
  ReleaseChecker& operator=(const ReleaseChecker&) = delete;

  static std::string current_version_string();
  static std::string default_manifest_url();
  static std::string default_release_page_url();
  static bool is_newer_version(const std::string& current, const std::string& candidate);

  void start_auto_check_if_due(
      const std::filesystem::path& user_data_dir,
      bool auto_enabled,
      int64_t last_check_unix,
      std::function<void(int64_t checked_unix, bool should_persist)> on_checked = {},
      std::function<void()> on_state_changed = {});

  void check_now(
      const std::filesystem::path& user_data_dir,
      std::function<void(int64_t checked_unix, bool should_persist)> on_checked = {},
      std::function<void()> on_state_changed = {});

  void cancel_and_join();
  ReleaseCheckSnapshot snapshot() const;

 private:
  void launch_worker(
      const std::filesystem::path& user_data_dir,
      bool manual,
      std::function<void(int64_t checked_unix, bool should_persist)> on_checked,
      std::function<void()> on_state_changed);

  mutable std::mutex mu_;
  ReleaseCheckSnapshot state_{};
  bool worker_running_ = false;
  bool active_run_manual_ = false;
  std::atomic<bool> cancel_flag_{false};
  std::thread worker_;
};

}  // namespace rt_amp::assets
