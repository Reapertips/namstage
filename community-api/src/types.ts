export type RigCategory = "dist" | "crunch" | "lead" | "clean" | "special";
export type RigSort = "featured" | "popular" | "latest" | "saved";
export type RigStatus = "active" | "hidden" | "deleted";
export type RigVisibility = "public" | "private";

export interface RuntimeSecrets {
  JWT_SECRET: string;
  EMAIL_HASH_PEPPER: string;
  GOOGLE_CLIENT_ID?: string;
  GOOGLE_CLIENT_SECRET?: string;
  RESEND_API_KEY?: string;
  TURNSTILE_SECRET_KEY?: string;
  REPORT_WEBHOOK_URL?: string;
}

export type AppEnv = Omit<Env, "AUTH_DEV_MODE" | "TURNSTILE_SITE_KEY" | "APP_ORIGIN" | "API_ORIGIN" | "EMAIL_FROM"> & {
  APP_ORIGIN: string;
  API_ORIGIN: string;
  EMAIL_FROM: string;
  TURNSTILE_SITE_KEY?: string;
  AUTH_DEV_MODE?: string;
} & Partial<RuntimeSecrets>;

export interface UserRow {
  id: string;
  handle: string;
  display_name: string;
  email_hash: string;
  email: string;
  avatar_url: string;
  bio: string;
  website_url: string;
  youtube_url: string;
  instagram_url: string;
  is_verified: number;
  is_admin: number;
  is_banned: number;
  in_private_circle?: number;
  created_at: number;
}

export interface PublicUser {
  id: string;
  handle: string;
  display_name: string;
  avatar_url: string;
  bio: string;
  website_url: string;
  youtube_url: string;
  instagram_url: string;
  is_verified: boolean;
  is_admin: boolean;
  created_at: number;
}

export interface PrivateUser extends PublicUser {
  email: string;
  in_private_circle: boolean;
}

export interface Tone3000Ref {
  tone_id: string;
  variant_id: string;
  title: string;
  creator: string;
  gear: string;
  format: string;
}

export interface ExternalPluginRef {
  format: "vst3" | "au";
  name: string;
  vendor: string;
  uid: string;
}

export interface ChainSummaryItem {
  type: string;
  label: string;
  enabled: boolean;
  chain?: "a" | "b";
  is_missing_risk?: boolean;
}

export interface RigRow {
  id: string;
  slug: string;
  author_id: string;
  title: string;
  category: RigCategory;
  note: string;
  gear_meta: string;
  tags_json: string;
  preset_json: string;
  chain_summary_json: string;
  tone3000_refs_json: string;
  external_plugins_json: string;
  has_external_plugins: number;
  board_image_key: string;
  visibility?: RigVisibility;
  bundle_key?: string;
  is_featured: number;
  status: RigStatus;
  downloads_count: number;
  favorites_count: number;
  comments_count?: number;
  reports_count: number;
  namstage_min_version: string;
  created_at: number;
  updated_at: number;
}

export interface RigWithAuthorRow extends RigRow {
  author_handle: string;
  author_display_name: string;
  author_avatar_url: string;
  author_is_verified: number;
  viewer_favorited?: number;
}

export interface RigSummary {
  id: string;
  slug: string;
  title: string;
  category: RigCategory;
  note: string;
  gear_meta: string;
  tags: string[];
  chain_summary: ChainSummaryItem[];
  tone3000_refs: Tone3000Ref[];
  external_plugins: ExternalPluginRef[];
  has_external_plugins: boolean;
  board_image_url: string;
  visibility: RigVisibility;
  has_bundle: boolean;
  is_featured: boolean;
  status: RigStatus;
  downloads_count: number;
  favorites_count: number;
  comments_count: number;
  reports_count: number;
  namstage_min_version: string;
  favorited_by_me: boolean;
  author: {
    id: string;
    handle: string;
    display_name: string;
    avatar_url: string;
    is_verified: boolean;
  };
  created_at: number;
  updated_at: number;
}

export interface RigDetail extends RigSummary {
  preset_json: Record<string, unknown>;
}

export interface AccessTokenPayload {
  sub: string;
  handle: string;
  is_admin: boolean;
  iat: number;
  exp: number;
  iss: string;
}

export interface AuthenticatedUser {
  row: UserRow;
  token: AccessTokenPayload;
}

export interface CommentAuthor {
  id: string;
  handle: string;
  display_name: string;
  avatar_url: string;
  is_verified: boolean;
}

export interface RigCommentItem {
  id: string;
  rig_id: string;
  parent_id: string | null;
  body: string;
  author: CommentAuthor;
  created_at: number;
  replies: RigCommentItem[];
}

export type NotificationType = "comment" | "reply";

export interface NotificationItem {
  id: string;
  type: NotificationType;
  rig_id: string;
  rig_slug: string;
  rig_title: string;
  rig_category: RigCategory;
  rig_visibility: RigVisibility;
  comment_id: string;
  comment_snippet: string;
  actor: CommentAuthor;
  is_read: boolean;
  created_at: number;
}
