import { z } from "zod";
import { canAccessPrivateCircle, getPepper, optionalAuth, requireAuth, toPublicUser } from "./auth";
import { decodeBase64Strict, hashWithPepper } from "./crypto";
import {
  errorResponse,
  getClientIpHash,
  jsonResponse,
  readBytesWithLimit,
  readJsonBodyWithLimit,
} from "./http";
import type {
  AppEnv,
  ChainSummaryItem,
  ExternalPluginRef,
  RigCategory,
  RigDetail,
  RigRow,
  RigSort,
  RigSummary,
  RigWithAuthorRow,
  Tone3000Ref,
  UserRow,
} from "./types";
import {
  MAX_AVATAR_PNG_BYTES,
  MAX_BOARD_PNG_BYTES,
  MAX_JSON_REQUEST_BYTES,
  MAX_MULTIPART_REQUEST_BYTES,
  MAX_PRIVATE_MULTIPART_REQUEST_BYTES,
  MAX_RIG_BUNDLE_BYTES,
  RIG_CATEGORIES,
  RIG_SORTS,
  isValidUuid,
  parseQueryInt,
  slugifyTitle,
  validateAvatarPng,
  validatePngThumbnail,
  validateRigSubmission,
} from "./validators";

const AUTO_HIDE_REPORT_THRESHOLD = 3;
const REPORTER_DAILY_REPORT_LIMIT = 10;
const NEW_ACCOUNT_DAYS = 7;
const NEW_ACCOUNT_DAILY_RIG_LIMIT = 5;
const ESTABLISHED_ACCOUNT_DAILY_RIG_LIMIT = 15;

const RIG_SUMMARY_COLUMNS = `
      r.id, r.slug, r.author_id, r.title, r.category, r.note, r.gear_meta, r.tags_json,
      '' AS preset_json,
      r.chain_summary_json, r.tone3000_refs_json, r.external_plugins_json,
      r.has_external_plugins, r.board_image_key, r.visibility, r.bundle_key, r.is_featured, r.status,
      r.downloads_count, r.favorites_count, r.comments_count, r.reports_count, r.namstage_min_version,
      r.created_at, r.updated_at`;

function escapeLikePattern(raw: string): string {
  return raw.replace(/[\\%_]/g, (ch) => `\\${ch}`);
}

function parseJsonArray<T>(raw: string): T[] {
  try {
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? (parsed as T[]) : [];
  } catch {
    return [];
  }
}

export function buildBoardImageUrl(
  key: string,
  apiOrigin: string,
  rigId?: string,
  visibility?: string,
  updatedAt?: number,
): string {
  if (!key) return "";
  const vSuffix = updatedAt && updatedAt > 0 ? `?v=${updatedAt}` : "";
  if (visibility === "private" && rigId) {
    return `${apiOrigin}/v1/rigs/${rigId}/board${vSuffix}`;
  }
  // key is "boards/<rig_id>.png"
  return `${apiOrigin}/media/${key}${vSuffix}`;
}

export function formatRigSummary(row: RigWithAuthorRow, apiOrigin: string): RigSummary {
  const visibility = row.visibility === "private" ? "private" : "public";
  const vTs = row.updated_at > row.created_at ? row.updated_at : 0;
  return {
    id: row.id,
    slug: row.slug,
    title: row.title,
    category: row.category,
    note: row.note,
    gear_meta: row.gear_meta,
    tags: parseJsonArray<string>(row.tags_json || "[]"),
    chain_summary: parseJsonArray<ChainSummaryItem>(row.chain_summary_json),
    tone3000_refs: parseJsonArray<Tone3000Ref>(row.tone3000_refs_json),
    external_plugins: parseJsonArray<ExternalPluginRef>(row.external_plugins_json),
    has_external_plugins: row.has_external_plugins === 1,
    board_image_url: buildBoardImageUrl(row.board_image_key, apiOrigin, row.id, visibility, vTs),
    visibility,
    has_bundle: Boolean(row.bundle_key && row.bundle_key.length > 0),
    is_featured: row.is_featured === 1,
    status: row.status,
    downloads_count: row.downloads_count,
    favorites_count: row.favorites_count,
    comments_count: Number(row.comments_count ?? 0),
    reports_count: row.reports_count,
    namstage_min_version: row.namstage_min_version,
    favorited_by_me: row.viewer_favorited === 1,
    author: {
      id: row.author_id,
      handle: row.author_handle,
      display_name: row.author_display_name,
      avatar_url: row.author_avatar_url,
      is_verified: row.author_is_verified === 1,
    },
    created_at: row.created_at,
    updated_at: row.updated_at,
  };
}

export function formatRigDetail(row: RigWithAuthorRow, apiOrigin: string): RigDetail {
  let presetObj: Record<string, unknown> = {};
  try {
    const parsed = JSON.parse(row.preset_json);
    if (typeof parsed === "object" && parsed !== null && !Array.isArray(parsed)) {
      presetObj = parsed as Record<string, unknown>;
    }
  } catch {
    presetObj = {};
  }
  return {
    ...formatRigSummary(row, apiOrigin),
    preset_json: presetObj,
  };
}

export async function queryRigByIdOrSlug(
  env: AppEnv,
  idOrSlug: string,
  viewerId: string | null,
  includeHidden = false,
  allowPrivate = false,
): Promise<RigWithAuthorRow | null> {
  const statusClause = includeHidden ? "r.status != 'deleted'" : "r.status = 'active'";
  const visClause = allowPrivate ? "1 = 1" : "r.visibility = 'public'";
  const whereKey = isValidUuid(idOrSlug) ? "(r.id = ? OR r.slug = ?)" : "r.slug = ?";
  const viewerExpr = viewerId
    ? "CASE WHEN EXISTS (SELECT 1 FROM favorites f WHERE f.rig_id = r.id AND f.user_id = ?) THEN 1 ELSE 0 END AS viewer_favorited"
    : "0 AS viewer_favorited";

  const sql = `
    SELECT
      r.*,
      u.handle AS author_handle,
      u.display_name AS author_display_name,
      u.avatar_url AS author_avatar_url,
      u.is_verified AS author_is_verified,
      ${viewerExpr}
    FROM rigs r
    JOIN users u ON u.id = r.author_id
    WHERE ${whereKey} AND ${statusClause} AND ${visClause} AND u.is_banned = 0
    LIMIT 1
  `;

  const stmt = env.DB.prepare(sql);
  const keyBinds = isValidUuid(idOrSlug) ? [idOrSlug, idOrSlug] : [idOrSlug];
  const row = viewerId
    ? await stmt.bind(viewerId, ...keyBinds).first<RigWithAuthorRow>()
    : await stmt.bind(...keyBinds).first<RigWithAuthorRow>();
  return row ?? null;
}

export async function handleListRigs(request: Request, env: AppEnv): Promise<Response> {
  const url = new URL(request.url);
  const q = (url.searchParams.get("q") ?? "").trim().slice(0, 80);
  const catParam = (url.searchParams.get("cat") ?? "").trim().toLowerCase();
  const sortParam = (url.searchParams.get("sort") ?? "featured").trim().toLowerCase();
  const nativeOnly = url.searchParams.get("native_only") === "1";
  const compatParam = (url.searchParams.get("compat") ?? "").trim().toLowerCase();
  const typeParam = (url.searchParams.get("type") ?? "").trim().toLowerCase();
  const verifiedOnly = url.searchParams.get("verified") === "1";
  const featuredOnly = url.searchParams.get("featured") === "1";
  const favOnly = url.searchParams.get("fav") === "1";
  const tagParams = url.searchParams
    .getAll("tag")
    .flatMap((v) => v.split(","))
    .map((v) => v.trim().toLowerCase())
    .filter((v) => /^[a-z0-9 -]{1,24}$/.test(v))
    .slice(0, 6);
  const authorHandle = (url.searchParams.get("author") ?? "").trim().toLowerCase().replace(/^@/, "");
  const page = parseQueryInt(url.searchParams.get("page"), 1, 1, 1000);
  const pageSize = parseQueryInt(url.searchParams.get("page_size"), 24, 1, 60);
  const offset = (page - 1) * pageSize;

  const sort: RigSort = RIG_SORTS.includes(sortParam as RigSort) ? (sortParam as RigSort) : "featured";
  const cat: RigCategory | null = RIG_CATEGORIES.includes(catParam as RigCategory)
    ? (catParam as RigCategory)
    : null;

  const viewer = await optionalAuth(request, env);
  const viewerId = viewer?.row.id ?? null;
  const scopeParam = (url.searchParams.get("scope") ?? "public").trim().toLowerCase();

  const where: string[] = ["r.status = 'active'", "u.is_banned = 0"];
  const whereBinds: unknown[] = [];

  if (scopeParam === "private") {
    if (!canAccessPrivateCircle(viewer?.row ?? null)) {
      return errorResponse("not_found", "Route not found.", 404);
    }
    where.push("r.visibility = 'private'");
  } else {
    where.push("r.visibility = 'public'");
  }

  if (cat) {
    where.push("r.category = ?");
    whereBinds.push(cat);
  }
  if (nativeOnly) {
    where.push("r.has_external_plugins = 0");
  }
  if (compatParam === "native") {
    where.push("r.has_external_plugins = 0 AND (r.tone3000_refs_json = '[]' OR r.tone3000_refs_json = '')");
  } else if (compatParam === "vst3") {
    where.push("r.has_external_plugins = 1");
  } else if (compatParam === "t3k") {
    where.push("r.tone3000_refs_json != '[]' AND r.tone3000_refs_json != ''");
  }
  if (typeParam === "dual") {
    where.push("json_extract(r.preset_json, '$.dual_enabled') = 1");
  } else if (typeParam === "synth") {
    where.push("r.category = 'special'");
  } else if (typeParam === "single") {
    where.push(
      "(r.category != 'special' AND (json_extract(r.preset_json, '$.dual_enabled') IS NULL OR json_extract(r.preset_json, '$.dual_enabled') != 1))",
    );
  }
  if (verifiedOnly) {
    where.push("u.is_verified = 1");
  }
  if (featuredOnly) {
    where.push("r.is_featured = 1");
  }
  if (favOnly) {
    if (!viewerId) {
      if (request.headers.get("Authorization")) {
        return errorResponse("unauthorized", "Authentication required.", 401);
      }
      return jsonResponse({ items: [], page, page_size: pageSize, total: 0, has_more: false });
    }
    where.push("EXISTS (SELECT 1 FROM favorites f2 WHERE f2.rig_id = r.id AND f2.user_id = ?)");
    whereBinds.push(viewerId);
  }
  if (tagParams.length > 0) {
    const tagClauses = tagParams.map(() => "lower(r.tags_json) LIKE ? ESCAPE '\\'");
    where.push(`(${tagClauses.join(" OR ")})`);
    for (const t of tagParams) {
      whereBinds.push(`%"${escapeLikePattern(t)}"%`);
    }
  }
  if (authorHandle) {
    where.push("lower(u.handle) = ?");
    whereBinds.push(authorHandle);
  }
  if (q) {
    const pattern = `%${escapeLikePattern(q.toLowerCase())}%`;
    where.push(
      "(lower(r.title) LIKE ? ESCAPE '\\' OR lower(r.note) LIKE ? ESCAPE '\\' OR lower(r.gear_meta) LIKE ? ESCAPE '\\' OR lower(r.tags_json) LIKE ? ESCAPE '\\' OR lower(u.handle) LIKE ? ESCAPE '\\')",
    );
    whereBinds.push(pattern, pattern, pattern, pattern, pattern);
  }

  let orderBy = "r.is_featured DESC, r.downloads_count DESC, r.created_at DESC";
  if (sort === "popular") {
    orderBy = "r.downloads_count DESC, r.favorites_count DESC, r.created_at DESC";
  } else if (sort === "latest") {
    orderBy = "r.created_at DESC";
  } else if (sort === "saved") {
    orderBy = "r.favorites_count DESC, r.downloads_count DESC, r.created_at DESC";
  }

  const whereSql = where.join(" AND ");
  const viewerSelect = viewerId
    ? "CASE WHEN EXISTS (SELECT 1 FROM favorites f WHERE f.rig_id = r.id AND f.user_id = ?) THEN 1 ELSE 0 END AS viewer_favorited"
    : "0 AS viewer_favorited";

  const countSql = `SELECT COUNT(*) AS total FROM rigs r JOIN users u ON u.id = r.author_id WHERE ${whereSql}`;
  const listSql = `
    SELECT
      ${RIG_SUMMARY_COLUMNS},
      u.handle AS author_handle,
      u.display_name AS author_display_name,
      u.avatar_url AS author_avatar_url,
      u.is_verified AS author_is_verified,
      ${viewerSelect}
    FROM rigs r
    JOIN users u ON u.id = r.author_id
    WHERE ${whereSql}
    ORDER BY ${orderBy}
    LIMIT ? OFFSET ?
  `;

  const countStmt = env.DB.prepare(countSql).bind(...whereBinds);
  const listBinds = viewerId ? [viewerId, ...whereBinds, pageSize, offset] : [...whereBinds, pageSize, offset];
  const listStmt = env.DB.prepare(listSql).bind(...listBinds);

  const [countRes, listRes] = await Promise.all([
    countStmt.first<{ total: number }>(),
    listStmt.all<RigWithAuthorRow>(),
  ]);

  const total = countRes?.total ?? 0;
  const items = (listRes.results ?? []).map((row) => formatRigSummary(row, env.API_ORIGIN));

  return jsonResponse({
    items,
    page,
    page_size: pageSize,
    total,
    has_more: offset + items.length < total,
  });
}

export async function handleGetRig(
  request: Request,
  env: AppEnv,
  idOrSlug: string,
): Promise<Response> {
  const viewer = await optionalAuth(request, env);
  const allowPrivate = canAccessPrivateCircle(viewer?.row ?? null);
  const row = await queryRigByIdOrSlug(env, idOrSlug, viewer?.row.id ?? null, false, allowPrivate);
  if (!row) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  return jsonResponse({ rig: formatRigDetail(row, env.API_ORIGIN) });
}

async function generateUniqueSlug(env: AppEnv, title: string): Promise<string> {
  const base = slugifyTitle(title);
  const exists = await env.DB.prepare("SELECT id FROM rigs WHERE slug = ?")
    .bind(base)
    .first<{ id: string }>();
  if (!exists) return base;
  for (let i = 0; i < 6; i++) {
    const suffix = crypto.randomUUID().slice(0, 6);
    const candidate = `${base}-${suffix}`;
    const taken = await env.DB.prepare("SELECT id FROM rigs WHERE slug = ?")
      .bind(candidate)
      .first<{ id: string }>();
    if (!taken) return candidate;
  }
  return `${base}-${crypto.randomUUID().slice(0, 8)}`;
}

async function parseCreateRigRequest(
  request: Request,
  allowPrivateBundle: boolean,
): Promise<
  | {
      ok: true;
      payload: unknown;
      pngBytes: Uint8Array | null;
      bundleBytes: Uint8Array | null;
      visibility: "public" | "private";
    }
  | { ok: false; response: Response }
> {
  const ct = (request.headers.get("Content-Type") || "").toLowerCase();
  if (ct.includes("multipart/form-data")) {
    const declared = Number.parseInt(request.headers.get("Content-Length") ?? "0", 10);
    const maxBytes = allowPrivateBundle
      ? MAX_PRIVATE_MULTIPART_REQUEST_BYTES
      : MAX_MULTIPART_REQUEST_BYTES;
    if (Number.isFinite(declared) && declared > maxBytes) {
      return {
        ok: false,
        response: errorResponse("payload_too_large", "Upload exceeds maximum allowed size.", 413),
      };
    }
    let form: FormData;
    try {
      form = await request.formData();
    } catch {
      return {
        ok: false,
        response: errorResponse("invalid_multipart", "Could not parse multipart upload.", 400),
      };
    }
    const parseJsonField = (name: string, fallback: unknown): unknown => {
      const v = form.get(name);
      if (typeof v !== "string" || !v.trim()) return fallback;
      try {
        return JSON.parse(v);
      } catch {
        return v;
      }
    };
    const rawVis = typeof form.get("visibility") === "string"
      ? String(form.get("visibility")).trim().toLowerCase()
      : "public";
    const visibility: "public" | "private" = rawVis === "private" ? "private" : "public";
    let pngBytes: Uint8Array | null = null;
    const imgField = form.get("board_image");
    if (imgField && typeof imgField !== "string") {
      if (imgField.size > MAX_BOARD_PNG_BYTES) {
        return {
          ok: false,
          response: errorResponse(
            "image_too_large",
            `Board thumbnail exceeds the ${MAX_BOARD_PNG_BYTES} byte limit.`,
            400,
          ),
        };
      }
      pngBytes = new Uint8Array(await imgField.arrayBuffer());
    }
    let bundleBytes: Uint8Array | null = null;
    const bundleField = form.get("rig_bundle");
    if (bundleField && typeof bundleField !== "string") {
      if (bundleField.size > MAX_RIG_BUNDLE_BYTES) {
        return {
          ok: false,
          response: errorResponse(
            "bundle_too_large",
            `Rig bundle exceeds the ${Math.floor(MAX_RIG_BUNDLE_BYTES / (1024 * 1024))} MB limit.`,
            413,
          ),
        };
      }
      bundleBytes = new Uint8Array(await bundleField.arrayBuffer());
    }
    return {
      ok: true,
      payload: {
        title: form.get("title"),
        category: form.get("category"),
        note: form.get("note") ?? "",
        gear_meta: form.get("gear_meta") ?? "",
        tags: parseJsonField("tags", []),
        namstage_min_version: form.get("namstage_min_version") ?? "2.0.0",
        preset_json: parseJsonField("preset_json", undefined),
        tone3000_refs: parseJsonField("tone3000_refs", []),
        external_plugins: parseJsonField("external_plugins", []),
      },
      pngBytes,
      bundleBytes,
      visibility,
    };
  }

  const read = await readJsonBodyWithLimit(request, MAX_JSON_REQUEST_BYTES);
  if (!read.ok) {
    return { ok: false, response: errorResponse(read.code, read.message, read.status) };
  }
  const rawObj =
    typeof read.data === "object" && read.data !== null
      ? (read.data as Record<string, unknown>)
      : {};
  const rawVis = typeof rawObj.visibility === "string" ? rawObj.visibility.trim().toLowerCase() : "public";
  const visibility: "public" | "private" = rawVis === "private" ? "private" : "public";
  return { ok: true, payload: read.data, pngBytes: null, bundleBytes: null, visibility };
}

function validateRigBundleZip(bytes: Uint8Array): boolean {
  if (bytes.byteLength < 22 || bytes.byteLength > MAX_RIG_BUNDLE_BYTES) return false;
  return bytes[0] === 0x50 && bytes[1] === 0x4b && bytes[2] === 0x03 && bytes[3] === 0x04;
}

export async function handleCreateRig(request: Request, env: AppEnv): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  const user = authCheck.auth.row;

  // Enforce per-user daily upload rate limit
  const now = Math.floor(Date.now() / 1000);
  const accountAgeDays = (now - user.created_at) / 86400;
  const dailyLimit =
    accountAgeDays < NEW_ACCOUNT_DAYS
      ? NEW_ACCOUNT_DAILY_RIG_LIMIT
      : ESTABLISHED_ACCOUNT_DAILY_RIG_LIMIT;

  const dayStart = now - 86400;
  const recentRow = await env.DB.prepare(
    "SELECT COUNT(*) AS cnt FROM rigs WHERE author_id = ? AND created_at >= ?",
  )
    .bind(user.id, dayStart)
    .first<{ cnt: number }>();

  if ((recentRow?.cnt ?? 0) >= dailyLimit) {
    return errorResponse(
      "rate_limited",
      `Daily publish limit reached (${dailyLimit} rigs per 24 hours).`,
      429,
    );
  }

  const inCircle = canAccessPrivateCircle(user);
  const parsedReq = await parseCreateRigRequest(request, inCircle);
  if (!parsedReq.ok) return parsedReq.response;

  const isPrivate = parsedReq.visibility === "private";
  if (isPrivate && !inCircle) {
    return errorResponse("not_found", "Route not found.", 404);
  }
  if (!isPrivate && parsedReq.bundleBytes) {
    return errorResponse("invalid_request", "Rig bundles are not allowed on public rigs.", 400);
  }
  if (parsedReq.bundleBytes && !validateRigBundleZip(parsedReq.bundleBytes)) {
    return errorResponse("invalid_bundle", "Rig bundle must be a valid .namrig archive.", 400);
  }

  const validation = validateRigSubmission(parsedReq.payload, {
    allowPrivateAssets: isPrivate,
  });
  if (!validation.ok) {
    return errorResponse(validation.code, validation.message, 400, {
      ...(validation.blockedFile ? { blocked_file: validation.blockedFile } : {}),
    });
  }

  // Validate optional board thumbnail PNG (from multipart OR JSON base64)
  let pngBytes: Uint8Array | null = parsedReq.pngBytes;
  if (!pngBytes && validation.board_image_png_b64) {
    const cleanedB64 = validation.board_image_png_b64.replace(/^data:image\/png;base64,/i, "");
    const decoded = decodeBase64Strict(cleanedB64);
    if (!decoded) {
      return errorResponse("invalid_image", "board_image_png_b64 is not valid base64.", 400);
    }
    pngBytes = decoded;
  }

  if (pngBytes) {
    const pngCheck = validatePngThumbnail(pngBytes);
    if (!pngCheck.ok) {
      return errorResponse(pngCheck.code, pngCheck.message, 400);
    }
  }

  const rigId = crypto.randomUUID();
  let slug = isPrivate
    ? `p-${crypto.randomUUID().replace(/-/g, "").slice(0, 16)}`
    : await generateUniqueSlug(env, validation.value.title);
  let boardImageKey = "";
  let bundleKey = "";

  if (pngBytes) {
    boardImageKey = isPrivate ? `private/boards/${rigId}.png` : `boards/${rigId}.png`;
    await env.MEDIA_BUCKET.put(boardImageKey, pngBytes, {
      httpMetadata: {
        contentType: "image/png",
        cacheControl: isPrivate ? "private, no-store" : "public, max-age=31536000, immutable",
      },
    });
  }

  if (isPrivate && parsedReq.bundleBytes) {
    bundleKey = `private/bundles/${rigId}.namrig`;
    await env.MEDIA_BUCKET.put(bundleKey, parsedReq.bundleBytes, {
      httpMetadata: {
        contentType: "application/zip",
        cacheControl: "private, no-store",
      },
    });
  }

  let inserted = false;
  let lastInsertErr: unknown = null;
  for (let attempt = 0; attempt < 4; attempt++) {
    try {
      await env.DB.prepare(
        `INSERT INTO rigs (
          id, slug, author_id, title, category, note, gear_meta, tags_json,
          preset_json, chain_summary_json, tone3000_refs_json, external_plugins_json,
          has_external_plugins, board_image_key, visibility, bundle_key, is_featured, status,
          downloads_count, favorites_count, reports_count, namstage_min_version,
          created_at, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, 'active', 0, 0, 0, ?, ?, ?)`,
      )
        .bind(
          rigId,
          slug,
          user.id,
          validation.value.title,
          validation.value.category,
          validation.value.note,
          validation.value.gear_meta,
          JSON.stringify(validation.value.tags),
          validation.value.preset_json_str,
          JSON.stringify(validation.value.chain_summary),
          JSON.stringify(validation.value.tone3000_refs),
          JSON.stringify(validation.value.external_plugins),
          validation.value.has_external_plugins ? 1 : 0,
          boardImageKey,
          isPrivate ? "private" : "public",
          bundleKey,
          validation.value.namstage_min_version,
          now,
          now,
        )
        .run();
      inserted = true;
      break;
    } catch (err) {
      lastInsertErr = err;
      const msg = err instanceof Error ? err.message : String(err);
      if (/UNIQUE constraint failed:\s*rigs\.slug/i.test(msg) && attempt < 3) {
        slug = isPrivate
          ? `p-${crypto.randomUUID().replace(/-/g, "").slice(0, 16)}`
          : `${slugifyTitle(validation.value.title)}-${crypto.randomUUID().slice(0, 6)}`;
        continue;
      }
      break;
    }
  }
  if (!inserted) {
    if (boardImageKey) {
      await env.MEDIA_BUCKET.delete(boardImageKey);
    }
    if (bundleKey) {
      await env.MEDIA_BUCKET.delete(bundleKey);
    }
    throw lastInsertErr;
  }

  const created = await queryRigByIdOrSlug(env, rigId, user.id, false, isPrivate);
  if (!created) {
    return errorResponse("internal_error", "Could not load created rig.", 500);
  }
  return jsonResponse({ rig: formatRigDetail(created, env.API_ORIGIN) }, 201);
}

const UpdateRigSchema = z.object({
  title: z.string().trim().min(3, "Title must be at least 3 characters.").max(60, "Title must be 60 characters or fewer.").optional(),
  category: z.enum(["dist", "crunch", "lead", "clean", "special"]).optional(),
  note: z.string().trim().max(500, "Note must be 500 characters or fewer.").optional(),
  gear_meta: z.string().trim().max(80, "Gear tag must be 80 characters or fewer.").optional(),
  tags: z.array(z.string().trim().min(1).max(24)).max(3).optional(),
  board_image_png_b64: z.string().max(Math.ceil((MAX_BOARD_PNG_BYTES * 4) / 3) + 64).optional(),
});

export async function handleUpdateRig(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  const user = authCheck.auth.row;

  const existing = await env.DB.prepare("SELECT * FROM rigs WHERE id = ? AND status != 'deleted'")
    .bind(rigId)
    .first<RigRow>();
  if (!existing || (existing.visibility === "private" && !canAccessPrivateCircle(user))) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  if (existing.author_id !== user.id && user.is_admin !== 1) {
    return errorResponse("forbidden", "You do not have permission to edit this rig.", 403);
  }

  const read = await readJsonBodyWithLimit(request, MAX_JSON_REQUEST_BYTES);
  if (!read.ok) {
    return errorResponse(read.code, read.message, read.status);
  }
  const parsed = UpdateRigSchema.safeParse(read.data);
  if (!parsed.success) {
    return errorResponse("validation_error", parsed.error.issues[0]?.message ?? "Invalid rig update.", 400);
  }

  const nextTitle = parsed.data.title ?? existing.title;
  const nextCat = parsed.data.category ?? existing.category;
  const nextNote = parsed.data.note !== undefined ? parsed.data.note : existing.note;
  const nextGear = parsed.data.gear_meta !== undefined ? parsed.data.gear_meta : existing.gear_meta;
  let nextTagsJson = existing.tags_json;
  if (parsed.data.tags !== undefined) {
    const seen = new Set<string>();
    const cleanTags: string[] = [];
    for (const t of parsed.data.tags) {
      const clean = t.trim().replace(/\s+/g, " ");
      const k = clean.toLowerCase();
      if (!clean || seen.has(k)) continue;
      seen.add(k);
      cleanTags.push(clean);
      if (cleanTags.length >= 3) break;
    }
    nextTagsJson = JSON.stringify(cleanTags);
  }

  const isPrivate = existing.visibility === "private";
  let nextBoardKey = existing.board_image_key;
  if (parsed.data.board_image_png_b64) {
    const cleanedB64 = parsed.data.board_image_png_b64.replace(/^data:image\/png;base64,/i, "");
    const decoded = decodeBase64Strict(cleanedB64);
    if (!decoded) {
      return errorResponse("invalid_image", "board_image_png_b64 is not valid base64.", 400);
    }
    const pngCheck = validatePngThumbnail(decoded);
    if (!pngCheck.ok) {
      return errorResponse(pngCheck.code, pngCheck.message, 400);
    }
    nextBoardKey = isPrivate ? `private/boards/${rigId}.png` : `boards/${rigId}.png`;
    await env.MEDIA_BUCKET.put(nextBoardKey, decoded, {
      httpMetadata: {
        contentType: "image/png",
        cacheControl: isPrivate ? "private, no-store" : "public, max-age=31536000, immutable",
      },
    });
  }

  const now = Math.max(Math.floor(Date.now() / 1000), existing.updated_at + 1);
  await env.DB.prepare(
    `UPDATE rigs
     SET title = ?, category = ?, note = ?, gear_meta = ?, tags_json = ?, board_image_key = ?, updated_at = ?
     WHERE id = ?`,
  )
    .bind(nextTitle, nextCat, nextNote, nextGear, nextTagsJson, nextBoardKey, now, rigId)
    .run();

  const updated = await queryRigByIdOrSlug(env, rigId, user.id, false, isPrivate);
  if (!updated) {
    return errorResponse("internal_error", "Could not load updated rig.", 500);
  }
  return jsonResponse({ rig: formatRigDetail(updated, env.API_ORIGIN) });
}

export async function handleDeleteRig(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  const user = authCheck.auth.row;

  const existing = await env.DB.prepare("SELECT * FROM rigs WHERE id = ? AND status != 'deleted'")
    .bind(rigId)
    .first<RigRow>();
  if (!existing || (existing.visibility === "private" && !canAccessPrivateCircle(user))) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  if (existing.author_id !== user.id && user.is_admin !== 1) {
    return errorResponse("forbidden", "You do not have permission to delete this rig.", 403);
  }

  const now = Math.floor(Date.now() / 1000);
  await env.DB.prepare("UPDATE rigs SET status = 'deleted', updated_at = ? WHERE id = ?")
    .bind(now, rigId)
    .run();

  if (existing.board_image_key) {
    await env.MEDIA_BUCKET.delete(existing.board_image_key);
  }
  if (existing.bundle_key) {
    await env.MEDIA_BUCKET.delete(existing.bundle_key);
  }
  return jsonResponse({ ok: true, id: rigId });
}

export async function handleGetPrivateBoard(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return errorResponse("not_found", "Media not found.", 404);
  if (!canAccessPrivateCircle(auth.auth.row)) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  if (!isValidUuid(rigId)) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  const row = await env.DB.prepare(
    "SELECT board_image_key FROM rigs WHERE id = ? AND visibility = 'private' AND status = 'active'",
  )
    .bind(rigId)
    .first<{ board_image_key: string }>();
  if (!row || !row.board_image_key) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  const obj = await env.MEDIA_BUCKET.get(row.board_image_key);
  if (!obj) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  return new Response(obj.body, {
    status: 200,
    headers: {
      "Content-Type": "image/png",
      "Cache-Control": "private, no-store",
      "X-Content-Type-Options": "nosniff",
    },
  });
}

export async function handleGetRigBundle(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return errorResponse("not_found", "Rig not found.", 404);
  if (!canAccessPrivateCircle(auth.auth.row)) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  if (!isValidUuid(rigId)) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  const row = await env.DB.prepare(
    "SELECT bundle_key FROM rigs WHERE id = ? AND visibility = 'private' AND status = 'active'",
  )
    .bind(rigId)
    .first<{ bundle_key: string }>();
  if (!row || !row.bundle_key) {
    return errorResponse("not_found", "Rig bundle not found.", 404);
  }
  const obj = await env.MEDIA_BUCKET.get(row.bundle_key);
  if (!obj) {
    return errorResponse("not_found", "Rig bundle not found.", 404);
  }
  return new Response(obj.body, {
    status: 200,
    headers: {
      "Content-Type": "application/zip",
      "Cache-Control": "private, no-store",
      "X-Content-Type-Options": "nosniff",
    },
  });
}

export async function handleRecordDownload(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const existing = await env.DB.prepare(
    "SELECT id, downloads_count, visibility FROM rigs WHERE id = ? AND status = 'active'",
  )
    .bind(rigId)
    .first<{ id: string; downloads_count: number; visibility: string }>();
  if (!existing) {
    return errorResponse("not_found", "Rig not found.", 404);
  }

  const viewer = await optionalAuth(request, env);
  if (existing.visibility === "private" && !canAccessPrivateCircle(viewer?.row ?? null)) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  const clientKey = viewer
    ? `u:${viewer.row.id}`
    : `ip:${await getClientIpHash(request, getPepper(env))}`;
  const now = Math.floor(Date.now() / 1000);
  const bucketHour = Math.floor(now / 3600);

  const ins = await env.DB.prepare(
    "INSERT OR IGNORE INTO download_events (rig_id, client_key, bucket_hour, created_at) VALUES (?, ?, ?, ?)",
  )
    .bind(rigId, clientKey, bucketHour, now)
    .run();

  const counted = (ins.meta.changes ?? 0) === 1;
  if (counted) {
    await env.DB.prepare("UPDATE rigs SET downloads_count = downloads_count + 1 WHERE id = ?")
      .bind(rigId)
      .run();
  }
  const updated = await env.DB.prepare("SELECT downloads_count FROM rigs WHERE id = ?")
    .bind(rigId)
    .first<{ downloads_count: number }>();

  return jsonResponse({
    ok: true,
    counted,
    downloads_count: updated?.downloads_count ?? existing.downloads_count,
  });
}

export async function handleAddFavorite(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  const userId = authCheck.auth.row.id;

  const existing = await env.DB.prepare("SELECT id, visibility FROM rigs WHERE id = ? AND status = 'active'")
    .bind(rigId)
    .first<{ id: string; visibility: string }>();
  if (!existing || (existing.visibility === "private" && !canAccessPrivateCircle(authCheck.auth.row))) {
    return errorResponse("not_found", "Rig not found.", 404);
  }

  const now = Math.floor(Date.now() / 1000);
  await env.DB.batch([
    env.DB.prepare(
      "INSERT OR IGNORE INTO favorites (user_id, rig_id, created_at) VALUES (?, ?, ?)",
    ).bind(userId, rigId, now),
    env.DB.prepare(
      "UPDATE rigs SET favorites_count = (SELECT COUNT(*) FROM favorites WHERE rig_id = ?) WHERE id = ?",
    ).bind(rigId, rigId),
  ]);
  const updated = await env.DB.prepare("SELECT favorites_count FROM rigs WHERE id = ?")
    .bind(rigId)
    .first<{ favorites_count: number }>();

  return jsonResponse({
    ok: true,
    favorited: true,
    favorites_count: updated?.favorites_count ?? 0,
  });
}

export async function handleRemoveFavorite(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  const userId = authCheck.auth.row.id;

  await env.DB.batch([
    env.DB.prepare("DELETE FROM favorites WHERE user_id = ? AND rig_id = ?").bind(userId, rigId),
    env.DB.prepare(
      "UPDATE rigs SET favorites_count = (SELECT COUNT(*) FROM favorites WHERE rig_id = ?) WHERE id = ?",
    ).bind(rigId, rigId),
  ]);
  const updated = await env.DB.prepare("SELECT favorites_count FROM rigs WHERE id = ?")
    .bind(rigId)
    .first<{ favorites_count: number }>();

  return jsonResponse({
    ok: true,
    favorited: false,
    favorites_count: updated?.favorites_count ?? 0,
  });
}

const ReportSchema = z.object({
  reason: z.string().trim().min(3, "Please provide a brief reason.").max(280),
});

export async function handleReportRig(
  request: Request,
  env: AppEnv,
  ctx: ExecutionContext,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;

  const body = await readJsonBodyWithLimit(request, 8 * 1024);
  if (!body.ok) return errorResponse(body.code, body.message, body.status);
  const parsed = ReportSchema.safeParse(body.data);
  if (!parsed.success) {
    return errorResponse("validation_error", parsed.error.issues[0]?.message ?? "Reason is required.", 400);
  }

  const rig = await env.DB.prepare(
    "SELECT id, slug, title, status, visibility, is_featured, reports_count FROM rigs WHERE id = ? AND status != 'deleted'",
  )
    .bind(rigId)
    .first<{
      id: string;
      slug: string;
      title: string;
      status: string;
      visibility: string;
      is_featured: number;
      reports_count: number;
    }>();
  if (!rig || rig.visibility === "private") {
    return errorResponse("not_found", "Rig not found.", 404);
  }

  const reporterKey = `u:${authCheck.auth.row.id}`;
  const now = Math.floor(Date.now() / 1000);

  const recentReports = await env.DB.prepare(
    "SELECT COUNT(*) AS cnt FROM reports WHERE reporter_key = ? AND created_at >= ?",
  )
    .bind(reporterKey, now - 86400)
    .first<{ cnt: number }>();
  if ((recentReports?.cnt ?? 0) >= REPORTER_DAILY_REPORT_LIMIT) {
    return errorResponse(
      "rate_limited",
      "Daily report limit reached. Please try again later.",
      429,
    );
  }

  const ins = await env.DB.prepare(
    "INSERT OR IGNORE INTO reports (id, rig_id, reporter_key, reason, created_at) VALUES (?, ?, ?, ?, ?)",
  )
    .bind(crypto.randomUUID(), rigId, reporterKey, parsed.data.reason, now)
    .run();

  if ((ins.meta.changes ?? 0) === 0) {
    return errorResponse("already_reported", "You have already reported this rig.", 409);
  }

  const countRow = await env.DB.prepare("SELECT COUNT(*) AS cnt FROM reports WHERE rig_id = ?")
    .bind(rigId)
    .first<{ cnt: number }>();
  const reportsCount = countRow?.cnt ?? rig.reports_count + 1;
  // Exempt featured / editorial picks from automatic hiding (still notify moderators via webhook).
  const shouldHide =
    reportsCount >= AUTO_HIDE_REPORT_THRESHOLD &&
    rig.status === "active" &&
    rig.is_featured !== 1;

  if (shouldHide) {
    await env.DB.prepare(
      "UPDATE rigs SET reports_count = ?, status = 'hidden', updated_at = ? WHERE id = ?",
    )
      .bind(reportsCount, now, rigId)
      .run();

    if (env.REPORT_WEBHOOK_URL) {
      ctx.waitUntil(
        fetch(env.REPORT_WEBHOOK_URL, {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({
            event: "rig_auto_hidden",
            rig_id: rig.id,
            slug: rig.slug,
            title: rig.title,
            reports_count: reportsCount,
            latest_reason: parsed.data.reason,
            url: `${env.APP_ORIGIN}/rigs/${rig.slug}`,
          }),
        })
          .then(() => undefined)
          .catch((err) => {
            console.error(JSON.stringify({ message: "report_webhook_failed", error: String(err) }));
          }),
      );
    }
  } else {
    await env.DB.prepare("UPDATE rigs SET reports_count = ?, updated_at = ? WHERE id = ?")
      .bind(reportsCount, now, rigId)
      .run();
  }

  return jsonResponse({
    ok: true,
    reports_count: reportsCount,
    status: shouldHide ? "hidden" : rig.status,
  });
}

const FeatureSchema = z.object({
  featured: z.boolean().optional(),
});

export async function handleAdminFeatureRig(
  request: Request,
  env: AppEnv,
  rigId: string,
): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  if (authCheck.auth.row.is_admin !== 1) {
    return errorResponse("forbidden", "Admin privileges required.", 403);
  }

  const rig = await env.DB.prepare(
    "SELECT id, is_featured, visibility FROM rigs WHERE id = ? AND status != 'deleted'",
  )
    .bind(rigId)
    .first<{ id: string; is_featured: number; visibility: string }>();
  if (!rig) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  if (rig.visibility === "private") {
    return errorResponse("invalid_request", "Private rigs cannot be featured.", 400);
  }

  let nextFeatured = rig.is_featured === 1 ? 0 : 1;
  const ct = (request.headers.get("Content-Type") || "").toLowerCase();
  if (ct.includes("application/json")) {
    const body = await readJsonBodyWithLimit(request, 2048);
    if (body.ok) {
      const parsed = FeatureSchema.safeParse(body.data);
      if (parsed.success && typeof parsed.data.featured === "boolean") {
        nextFeatured = parsed.data.featured ? 1 : 0;
      }
    }
  }

  const now = Math.floor(Date.now() / 1000);
  await env.DB.prepare("UPDATE rigs SET is_featured = ?, updated_at = ? WHERE id = ?")
    .bind(nextFeatured, now, rigId)
    .run();

  return jsonResponse({ ok: true, id: rigId, is_featured: nextFeatured === 1 });
}

export async function queryUserProfile(
  env: AppEnv,
  rawHandle: string,
  page: number,
  pageSize: number,
  viewerId: string | null,
): Promise<{
  user: UserRow;
  stats: { rigs_count: number; total_downloads: number; total_favorites: number };
  items: RigSummary[];
  total: number;
} | null> {
  const handle = rawHandle.trim().toLowerCase().replace(/^@/, "");
  const user = await env.DB.prepare(
    "SELECT * FROM users WHERE lower(handle) = ? AND is_banned = 0",
  )
    .bind(handle)
    .first<UserRow>();
  if (!user) return null;

  const statsRow = await env.DB.prepare(
    "SELECT COUNT(*) AS rigs_count, COALESCE(SUM(downloads_count), 0) AS total_downloads, COALESCE(SUM(favorites_count), 0) AS total_favorites FROM rigs WHERE author_id = ? AND status = 'active' AND visibility = 'public'",
  )
    .bind(user.id)
    .first<{ rigs_count: number; total_downloads: number; total_favorites: number }>();

  const offset = (page - 1) * pageSize;
  const viewerSelect = viewerId
    ? "CASE WHEN EXISTS (SELECT 1 FROM favorites f WHERE f.rig_id = r.id AND f.user_id = ?) THEN 1 ELSE 0 END AS viewer_favorited"
    : "0 AS viewer_favorited";

  const listSql = `
    SELECT
      ${RIG_SUMMARY_COLUMNS},
      u.handle AS author_handle,
      u.display_name AS author_display_name,
      u.avatar_url AS author_avatar_url,
      u.is_verified AS author_is_verified,
      ${viewerSelect}
    FROM rigs r
    JOIN users u ON u.id = r.author_id
    WHERE r.author_id = ? AND r.status = 'active' AND r.visibility = 'public'
    ORDER BY r.created_at DESC
    LIMIT ? OFFSET ?
  `;
  const listStmt = viewerId
    ? env.DB.prepare(listSql).bind(viewerId, user.id, pageSize, offset)
    : env.DB.prepare(listSql).bind(user.id, pageSize, offset);

  const listRes = await listStmt.all<RigWithAuthorRow>();
  const rigsCount = statsRow?.rigs_count ?? 0;

  return {
    user,
    stats: {
      rigs_count: rigsCount,
      total_downloads: statsRow?.total_downloads ?? 0,
      total_favorites: statsRow?.total_favorites ?? 0,
    },
    items: (listRes.results ?? []).map((r) => formatRigSummary(r, env.API_ORIGIN)),
    total: rigsCount,
  };
}

export async function handleGetUserProfile(
  request: Request,
  env: AppEnv,
  rawHandle: string,
): Promise<Response> {
  const url = new URL(request.url);
  const page = parseQueryInt(url.searchParams.get("page"), 1, 1, 1000);
  const pageSize = parseQueryInt(url.searchParams.get("page_size"), 24, 1, 60);
  const viewer = await optionalAuth(request, env);

  const profile = await queryUserProfile(env, rawHandle, page, pageSize, viewer?.row.id ?? null);
  if (!profile) {
    return errorResponse("not_found", "User not found.", 404);
  }

  return jsonResponse({
    user: toPublicUser(profile.user),
    stats: profile.stats,
    rigs: {
      items: profile.items,
      page,
      page_size: pageSize,
      total: profile.total,
      has_more: (page - 1) * pageSize + profile.items.length < profile.total,
    },
  });
}

export async function handleGetBoardMedia(
  env: AppEnv,
  filename: string,
): Promise<Response> {
  if (!/^[0-9a-f-]{36}\.png$/i.test(filename)) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  const key = `boards/${filename}`;
  const obj = await env.MEDIA_BUCKET.get(key);
  if (!obj) {
    return errorResponse("not_found", "Media not found.", 404);
  }
  return new Response(obj.body, {
    status: 200,
    headers: {
      "Content-Type": "image/png",
      "Cache-Control": "public, max-age=31536000, immutable",
      "X-Content-Type-Options": "nosniff",
      "Content-Security-Policy": "sandbox",
      "Cross-Origin-Resource-Policy": "cross-origin",
      "Access-Control-Allow-Origin": "*",
    },
  });
}

const AvatarUploadSchema = z.object({
  avatar_png_base64: z.string().min(10).max(Math.ceil((MAX_AVATAR_PNG_BYTES * 4) / 3) + 64),
});

export async function handleUploadAvatar(request: Request, env: AppEnv): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;

  const now = Math.floor(Date.now() / 1000);
  const prevMatch = auth.auth.row.avatar_url.match(/[?&]v=(\d+)/);
  if (prevMatch?.[1]) {
    const prevTs = Number.parseInt(prevMatch[1], 10);
    if (Number.isFinite(prevTs) && now - prevTs < 10) {
      return errorResponse("rate_limited", "Please wait a few seconds before updating your avatar again.", 429);
    }
  }

  const ct = (request.headers.get("Content-Type") || "").toLowerCase();
  let bytes: Uint8Array | null = null;

  if (ct.includes("application/json")) {
    const body = await readJsonBodyWithLimit(request, MAX_AVATAR_PNG_BYTES * 2);
    if (!body.ok) return errorResponse(body.code, body.message, body.status);
    const parsed = AvatarUploadSchema.safeParse(body.data);
    if (!parsed.success) {
      return errorResponse("invalid_request", "Missing avatar_png_base64.", 400);
    }
    const decoded = decodeBase64Strict(parsed.data.avatar_png_base64);
    if (!decoded) {
      return errorResponse("invalid_image", "Invalid base64 avatar PNG.", 400);
    }
    bytes = decoded;
  } else {
    const read = await readBytesWithLimit(request, MAX_AVATAR_PNG_BYTES);
    if (!read.ok) {
      return errorResponse(
        read.error === "too_large" ? "image_too_large" : "invalid_body",
        read.error === "too_large" ? "Avatar PNG exceeds 256 KB." : "Could not read avatar body.",
        read.error === "too_large" ? 413 : 400,
      );
    }
    bytes = read.bytes;
  }

  const check = validateAvatarPng(bytes);
  if (!check.ok) {
    return errorResponse(check.code, check.message, 400);
  }

  const userId = auth.auth.row.id;
  const key = `avatars/${userId}.png`;
  await env.MEDIA_BUCKET.put(key, bytes, {
    httpMetadata: { contentType: "image/png" },
  });

  const avatarUrl = `${env.API_ORIGIN}/media/avatars/${userId}.png?v=${now}`;
  await env.DB.prepare("UPDATE users SET avatar_url = ? WHERE id = ?")
    .bind(avatarUrl, userId)
    .run();

  const updated = await env.DB.prepare("SELECT * FROM users WHERE id = ?")
    .bind(userId)
    .first<UserRow>();
  return jsonResponse({
    ok: true,
    avatar_url: avatarUrl,
    user: updated ? toPublicUser(updated) : undefined,
  });
}

export async function handleGetAvatarMedia(
  env: AppEnv,
  filename: string,
): Promise<Response> {
  if (!/^[0-9a-f-]{36}\.png$/i.test(filename)) {
    return errorResponse("not_found", "Avatar not found.", 404);
  }
  const obj = await env.MEDIA_BUCKET.get(`avatars/${filename}`);
  if (!obj) {
    return errorResponse("not_found", "Avatar not found.", 404);
  }
  return new Response(obj.body, {
    status: 200,
    headers: {
      "Content-Type": "image/png",
      "Cache-Control": "public, max-age=3600",
      "X-Content-Type-Options": "nosniff",
      "Content-Security-Policy": "sandbox",
      "Cross-Origin-Resource-Policy": "cross-origin",
      "Access-Control-Allow-Origin": "*",
    },
  });
}
