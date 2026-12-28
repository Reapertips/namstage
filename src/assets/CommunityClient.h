#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "assets/Tone3000Client.h"

namespace rt_amp::assets {

inline constexpr const char* kDefaultCommunityApiOrigin = "https://api.namstage.com";
inline constexpr const char* kDefaultCommunityAppOrigin = "https://namstage.com";
inline constexpr size_t kCommunityBoardPngWidth = 640;
inline constexpr size_t kCommunityBoardPngHeight = 360;
inline constexpr size_t kCommunityMaxBoardPngBytes = 512 * 1024;
inline constexpr size_t kCommunityMaxExtFxStateB64Bytes = 64 * 1024;
inline constexpr uint64_t kCommunityBoardCacheMaxBytes = 100ull * 1024ull * 1024ull;

struct CommunityEndpoints {
  std::string api_origin = kDefaultCommunityApiOrigin;
  std::string app_origin = kDefaultCommunityAppOrigin;
};

struct CommunityAuthSession {
  std::string access_token;
  std::string refresh_token;
  int64_t expires_at_unix = 0;
  std::string user_id;
  std::string handle;
  std::string display_name;
  std::string avatar_url;
  std::string bio;
  std::string website_url;
  std::string youtube_url;
  std::string instagram_url;
  std::string email;
  bool is_verified = false;
  bool is_admin = false;
  bool in_private_circle = false;

  bool is_authenticated() const noexcept { return !access_token.empty(); }
};

struct CommunityTone3000Ref {
  std::string tone_id;
  std::string variant_id;
  std::string title;
  std::string creator;
  std::string gear;
  std::string format = "nam";
};

struct CommunityExternalPluginRef {
  std::string format;  // "vst3" or "au"
  std::string name;
  std::string vendor;
  std::string uid;
};

struct CommunityChainItem {
  std::string type;
  std::string label;
  bool enabled = true;
  std::string chain = "a";  // "a" or "b"
  bool is_missing_risk = false;
};

struct CommunityAuthor {
  std::string id;
  std::string handle;
  std::string display_name;
  std::string avatar_url;
  bool is_verified = false;
};

struct CommunityCommentItem {
  std::string id;
  std::string rig_id;
  std::string parent_id;
  std::string body;
  CommunityAuthor author{};
  int64_t created_at = 0;
  std::vector<CommunityCommentItem> replies;
};

struct CommunityNotificationItem {
  std::string id;
  std::string type;  // "comment" or "reply"
  std::string rig_id;
  std::string rig_slug;
  std::string rig_title;
  std::string rig_category = "dist";
  bool rig_is_private = false;
  std::string comment_id;
  std::string comment_snippet;
  CommunityAuthor actor{};
  bool is_read = false;
  int64_t created_at = 0;
};

struct CommunityRigItem {
  std::string id;
  std::string slug;
  std::string title;
  std::string category = "dist";  // dist|crunch|lead|clean|special
  std::string note;
  std::string gear_meta;
  std::vector<std::string> tags;
  std::vector<CommunityChainItem> chain_summary;
  std::vector<CommunityTone3000Ref> tone3000_refs;
  std::vector<CommunityExternalPluginRef> external_plugins;
  bool has_external_plugins = false;
  std::string board_image_url;
  std::string local_board_png_path;
  bool is_private = false;
  bool has_bundle = false;
  bool is_featured = false;
  std::string status = "active";
  int downloads_count = 0;
  int favorites_count = 0;
  int comments_count = 0;
  int reports_count = 0;
  std::string namstage_min_version = "2.0.0";
  bool favorited_by_me = false;
  CommunityAuthor author{};
  int64_t created_at = 0;
  int64_t updated_at = 0;
  bool has_preset_json = false;
  nlohmann::json preset_json;
};

struct CommunityFeedQuery {
  std::string query;
  std::string category;     // "" (all), "dist", "crunch", "lead", "clean", "special"
  std::string sort = "popular";  // "popular", "latest", "saved", "featured"
  bool native_only = false;
  bool fav_only = false;
  std::string compat;       // "", "native", "vst3", "t3k"
  std::string rig_type;     // "", "single", "dual", "synth"
  bool verified_only = false;
  bool featured_only = false;
  bool private_scope = false;
  std::vector<std::string> tags;
  std::string author;
  int page = 1;
  int page_size = 24;
};

struct CommunityFeedPage {
  std::vector<CommunityRigItem> items;
  int page = 1;
  int page_size = 24;
  int total = 0;
  bool has_more = false;
  int status_code = 0;
  std::string error;
};

struct CommunityUserProfile {
  std::string id;
  std::string handle;
  std::string display_name;
  std::string avatar_url;
  std::string bio;
  std::string website_url;
  std::string youtube_url;
  std::string instagram_url;
  bool is_verified = false;
  int rigs_count = 0;
  int total_downloads = 0;
  int total_favorites = 0;
  CommunityFeedPage rigs{};
};

struct PublishInspectionResult {
  nlohmann::json sanitized_preset_json;
  std::vector<std::string> factory_assets;
  std::vector<CommunityTone3000Ref> tone3000_refs;
  std::vector<CommunityExternalPluginRef> external_plugins;
  std::vector<std::string> blocked_custom_files;
  std::vector<std::string> warnings;

  bool can_publish() const noexcept { return blocked_custom_files.empty(); }
  bool has_external_plugins() const noexcept { return !external_plugins.empty(); }
};

struct CommunityPublishRequest {
  std::string title;
  std::string category = "dist";
  std::string note;
  std::string gear_meta;
  std::vector<std::string> tags;
  std::string namstage_min_version = "2.0.0";
  PublishInspectionResult inspection{};
  std::vector<uint8_t> board_png_bytes;
  bool is_private = false;
  std::vector<uint8_t> rig_bundle_bytes;
};

// Optional test/mock HTTP transport hook.
using CommunityHttpFn = std::function<Tone3000HttpResponse(
    const std::string& method,
    const std::string& url,
    const std::string& bearer_token,
    const std::string& content_type,
    const std::string& body)>;

class CommunityClient {
 public:
  static CommunityEndpoints default_endpoints();
  static std::string category_to_folder(const std::string& category);
  static std::string folder_to_category(const std::string& folder);
  static std::string build_rig_web_url(const std::string& slug,
                                       const CommunityEndpoints& ep = default_endpoints());
  static std::string build_profile_web_url(const std::string& handle,
                                           const CommunityEndpoints& ep = default_endpoints());
  static std::string build_auth_start_url(const std::string& api_origin,
                                          const std::string& redirect_uri,
                                          const std::string& code_challenge,
                                          const std::string& state);

  // Strict 4-bucket publish safety scanner (never mutates original preset JSON).
  static PublishInspectionResult inspect_rig_for_publish(const nlohmann::json& raw_preset_json);

  // TONE3000 local .t3kmeta lookup & t3k:// URI remapping helpers.
  static std::string find_local_t3k_asset(const std::filesystem::path& user_assets_root,
                                          const std::string& tone_id,
                                          const std::string& variant_id = {});
  static std::vector<CommunityTone3000Ref> collect_t3k_uris(const nlohmann::json& preset_json);
  static nlohmann::json remap_t3k_uris(
      const nlohmann::json& preset_json,
      const std::function<std::string(const std::string& tone_id, const std::string& variant_id)>&
          resolver);

  // Deterministic Blend2D 640x360 PNG pedalboard thumbnail renderer.
  static bool render_rig_board_png(const nlohmann::json& preset_json,
                                   const std::string& title,
                                   const std::string& category,
                                   std::vector<uint8_t>& out_png,
                                   std::string* out_error = nullptr);

  // Atomic session storage (0600 on POSIX).
  static bool save_session(const std::filesystem::path& session_file,
                           const CommunityAuthSession& session);
  static bool load_session(const std::filesystem::path& session_file,
                           CommunityAuthSession& out_session);
  static void clear_session(const std::filesystem::path& session_file);

  // Board PNG LRU disk cache (cap 100 MB).
  static void prune_board_cache_lru(const std::filesystem::path& cache_dir,
                                    uint64_t max_bytes = kCommunityBoardCacheMaxBytes);
  static bool is_valid_rig_id(const std::string& rig_id);
  static bool download_board_png_to_cache(const std::string& board_image_url,
                                          const std::string& rig_id,
                                          const std::filesystem::path& cache_dir,
                                          std::filesystem::path& out_path,
                                          const std::atomic<bool>* cancel_flag = nullptr,
                                          const CommunityHttpFn& http_override = {},
                                          const std::string& access_token = {});
  static bool download_rig_bundle(const CommunityEndpoints& endpoints,
                                  const std::string& access_token,
                                  const std::string& rig_id,
                                  const std::filesystem::path& dest_path,
                                  std::string* out_error = nullptr,
                                  const std::atomic<bool>* cancel_flag = nullptr,
                                  const CommunityHttpFn& http_override = {},
                                  int* out_status_code = nullptr);
  static bool create_circle_invite(const CommunityEndpoints& endpoints,
                                   const std::string& access_token,
                                   const std::string& note,
                                   int max_uses,
                                   int expires_days,
                                   std::string& out_invite_url,
                                   std::string* out_error = nullptr,
                                   const std::atomic<bool>* cancel_flag = nullptr,
                                   const CommunityHttpFn& http_override = {},
                                   int* out_status_code = nullptr);
  static bool download_avatar_to_cache(const std::string& avatar_url,
                                       const std::filesystem::path& cache_dir,
                                       std::filesystem::path& out_path,
                                       const std::atomic<bool>* cancel_flag = nullptr,
                                       const CommunityHttpFn& http_override = {});
  static bool upload_avatar_png(const CommunityEndpoints& endpoints,
                                const std::string& access_token,
                                const std::vector<uint8_t>& png_bytes,
                                std::string& out_avatar_url,
                                std::string* out_error = nullptr,
                                const std::atomic<bool>* cancel_flag = nullptr,
                                const CommunityHttpFn& http_override = {},
                                int* out_status_code = nullptr);
  static bool update_profile(const CommunityEndpoints& endpoints,
                             const std::string& access_token,
                             const std::string& display_name,
                             const std::string& bio,
                             const std::string& website_url,
                             const std::string& youtube_url,
                             const std::string& instagram_url,
                             CommunityAuthSession& in_out_session,
                             std::string* out_error = nullptr,
                             const std::atomic<bool>* cancel_flag = nullptr,
                             const CommunityHttpFn& http_override = {},
                             int* out_status_code = nullptr);

  // Passwordless browser loopback PKCE login (Google or 6-digit email code).
  static bool run_oauth_login(
      const CommunityEndpoints& endpoints,
      const std::filesystem::path& session_file,
      CommunityAuthSession& out_session,
      std::string* out_error = nullptr,
      const std::atomic<bool>* cancel_flag = nullptr,
      const std::function<bool(const std::string&)>& open_browser_override = {},
      int timeout_sec = 300,
      const CommunityHttpFn& http_override = {});

  // REST API helpers
  static bool refresh_access_token(const CommunityEndpoints& endpoints,
                                   CommunityAuthSession& session,
                                   std::string* out_error = nullptr,
                                   const std::atomic<bool>* cancel_flag = nullptr,
                                   const CommunityHttpFn& http_override = {},
                                   int* out_status_code = nullptr);
  static bool logout(const CommunityEndpoints& endpoints,
                     const std::string& refresh_token,
                     const std::atomic<bool>* cancel_flag = nullptr,
                     const CommunityHttpFn& http_override = {});
  static bool fetch_me(const CommunityEndpoints& endpoints,
                       CommunityAuthSession& session,
                       std::string* out_error = nullptr,
                       const std::atomic<bool>* cancel_flag = nullptr,
                       const CommunityHttpFn& http_override = {},
                       int* out_status_code = nullptr);
  static CommunityFeedPage fetch_rigs(const CommunityEndpoints& endpoints,
                                      const std::string& access_token,
                                      const CommunityFeedQuery& query,
                                      const std::atomic<bool>* cancel_flag = nullptr,
                                      const CommunityHttpFn& http_override = {});
  static bool fetch_rig_detail(const CommunityEndpoints& endpoints,
                               const std::string& access_token,
                               const std::string& id_or_slug,
                               CommunityRigItem& out_rig,
                               std::string* out_error = nullptr,
                               const std::atomic<bool>* cancel_flag = nullptr,
                               const CommunityHttpFn& http_override = {},
                               int* out_status_code = nullptr);
  static bool publish_rig(const CommunityEndpoints& endpoints,
                          const std::string& access_token,
                          const CommunityPublishRequest& req,
                          CommunityRigItem& out_rig,
                          std::string* out_error = nullptr,
                          const std::atomic<bool>* cancel_flag = nullptr,
                          const CommunityHttpFn& http_override = {},
                          int* out_status_code = nullptr);
  static bool update_rig(const CommunityEndpoints& endpoints,
                         const std::string& access_token,
                         const std::string& rig_id,
                         const std::string& title,
                         const std::string& category,
                         const std::string& note,
                         const std::string& gear_meta,
                         const std::vector<std::string>& tags,
                         const std::vector<uint8_t>& board_png_bytes,
                         CommunityRigItem& out_rig,
                         std::string* out_error = nullptr,
                         const std::atomic<bool>* cancel_flag = nullptr,
                         const CommunityHttpFn& http_override = {},
                         int* out_status_code = nullptr);
  static bool delete_rig(const CommunityEndpoints& endpoints,
                         const std::string& access_token,
                         const std::string& rig_id,
                         std::string* out_error = nullptr,
                         const std::atomic<bool>* cancel_flag = nullptr,
                         const CommunityHttpFn& http_override = {},
                         int* out_status_code = nullptr);
  static bool record_download(const CommunityEndpoints& endpoints,
                              const std::string& access_token,
                              const std::string& rig_id,
                              int* out_downloads_count = nullptr,
                              const std::atomic<bool>* cancel_flag = nullptr,
                              const CommunityHttpFn& http_override = {});
  static bool set_favorite(const CommunityEndpoints& endpoints,
                           const std::string& access_token,
                           const std::string& rig_id,
                           bool favorite,
                           int* out_favorites_count = nullptr,
                           std::string* out_error = nullptr,
                           const std::atomic<bool>* cancel_flag = nullptr,
                           const CommunityHttpFn& http_override = {},
                           int* out_status_code = nullptr);
  static bool report_rig(const CommunityEndpoints& endpoints,
                         const std::string& access_token,
                         const std::string& rig_id,
                         const std::string& reason,
                         std::string* out_error = nullptr,
                         const std::atomic<bool>* cancel_flag = nullptr,
                         const CommunityHttpFn& http_override = {},
                         int* out_status_code = nullptr);
  static bool fetch_user_profile(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& handle,
                                 int page,
                                 int page_size,
                                 CommunityUserProfile& out_profile,
                                 std::string* out_error = nullptr,
                                 const std::atomic<bool>* cancel_flag = nullptr,
                                 const CommunityHttpFn& http_override = {},
                                 int* out_status_code = nullptr);

  static bool fetch_rig_comments(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& id_or_slug,
                                 std::vector<CommunityCommentItem>& out_comments,
                                 int* out_total = nullptr,
                                 std::string* out_error = nullptr,
                                 const std::atomic<bool>* cancel_flag = nullptr,
                                 const CommunityHttpFn& http_override = {},
                                 int* out_status_code = nullptr);
  static bool post_rig_comment(const CommunityEndpoints& endpoints,
                               const std::string& access_token,
                               const std::string& id_or_slug,
                               const std::string& body,
                               const std::string& parent_id,
                               CommunityCommentItem& out_comment,
                               int* out_comments_count = nullptr,
                               std::string* out_error = nullptr,
                               const std::atomic<bool>* cancel_flag = nullptr,
                               const CommunityHttpFn& http_override = {},
                               int* out_status_code = nullptr);
  static bool delete_rig_comment(const CommunityEndpoints& endpoints,
                                 const std::string& access_token,
                                 const std::string& id_or_slug,
                                 const std::string& comment_id,
                                 int* out_comments_count = nullptr,
                                 std::string* out_error = nullptr,
                                 const std::atomic<bool>* cancel_flag = nullptr,
                                 const CommunityHttpFn& http_override = {},
                                 int* out_status_code = nullptr);
  static bool fetch_notifications(const CommunityEndpoints& endpoints,
                                  const std::string& access_token,
                                  std::vector<CommunityNotificationItem>& out_items,
                                  int* out_unread_count = nullptr,
                                  std::string* out_error = nullptr,
                                  const std::atomic<bool>* cancel_flag = nullptr,
                                  const CommunityHttpFn& http_override = {},
                                  int* out_status_code = nullptr);
  static bool mark_notifications_read(const CommunityEndpoints& endpoints,
                                      const std::string& access_token,
                                      const std::string& notification_id,
                                      bool mark_all,
                                      int* out_unread_count = nullptr,
                                      std::string* out_error = nullptr,
                                      const std::atomic<bool>* cancel_flag = nullptr,
                                      const CommunityHttpFn& http_override = {},
                                      int* out_status_code = nullptr);
};

}  // namespace rt_amp::assets
