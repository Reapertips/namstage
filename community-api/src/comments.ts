import { canAccessPrivateCircle, optionalAuth, requireAuth } from "./auth";
import { errorResponse, jsonResponse, readJsonBodyWithLimit } from "./http";
import { queryRigByIdOrSlug } from "./rigs";
import type {
  AppEnv,
  NotificationItem,
  NotificationType,
  RigCategory,
  RigCommentItem,
  RigVisibility,
} from "./types";
import { isValidUuid, parseQueryInt } from "./validators";

const MAX_COMMENT_BODY_CHARS = 500;
const HOURLY_COMMENT_LIMIT = 30;
const MAX_COMMENT_REQ_BYTES = 16 * 1024;

interface CommentRow {
  id: string;
  rig_id: string;
  author_id: string;
  parent_id: string | null;
  body: string;
  status: string;
  created_at: number;
  author_handle: string;
  author_display_name: string;
  author_avatar_url: string;
  author_is_verified: number;
}

interface NotificationRow {
  id: string;
  type: NotificationType;
  rig_id: string;
  rig_slug: string;
  rig_title: string;
  rig_category: RigCategory;
  rig_visibility: RigVisibility;
  comment_id: string;
  comment_body: string;
  read_at: number | null;
  created_at: number;
  actor_id: string;
  actor_handle: string;
  actor_display_name: string;
  actor_avatar_url: string;
  actor_is_verified: number;
}

function sanitizeCommentBody(raw: unknown): string | null {
  if (typeof raw !== "string") return null;
  const cleaned = raw
    .replace(/\r\n/g, "\n")
    .replace(/\r/g, "\n")
    .replace(/[\x00-\x08\x0B\x0C\x0E-\x1F\x7F]/g, "")
    .trim();
  if (!cleaned || cleaned.length > MAX_COMMENT_BODY_CHARS) return null;
  return cleaned;
}

function toCommentItem(row: CommentRow): RigCommentItem {
  return {
    id: row.id,
    rig_id: row.rig_id,
    parent_id: row.parent_id,
    body: row.body,
    author: {
      id: row.author_id,
      handle: row.author_handle,
      display_name: row.author_display_name,
      avatar_url: row.author_avatar_url,
      is_verified: row.author_is_verified === 1,
    },
    created_at: row.created_at,
    replies: [],
  };
}

function makeSnippet(body: string): string {
  const flat = body.replace(/\s+/g, " ").trim();
  if (flat.length <= 140) return flat;
  return `${flat.slice(0, 137)}...`;
}

export async function handleListRigComments(
  request: Request,
  env: AppEnv,
  idOrSlug: string,
): Promise<Response> {
  const viewer = await optionalAuth(request, env);
  const allowPrivate = canAccessPrivateCircle(viewer?.row ?? null);
  const rig = await queryRigByIdOrSlug(env, idOrSlug, viewer?.row.id ?? null, false, allowPrivate);
  if (!rig) {
    return errorResponse("not_found", "Rig not found.", 404);
  }

  const rows = await env.DB.prepare(
    `SELECT
      c.id, c.rig_id, c.author_id, c.parent_id, c.body, c.status, c.created_at,
      u.handle AS author_handle,
      u.display_name AS author_display_name,
      u.avatar_url AS author_avatar_url,
      u.is_verified AS author_is_verified
    FROM rig_comments c
    JOIN users u ON u.id = c.author_id
    WHERE c.rig_id = ? AND c.status = 'active' AND u.is_banned = 0
    ORDER BY c.created_at ASC
    LIMIT 200`,
  )
    .bind(rig.id)
    .all<CommentRow>();

  const roots: RigCommentItem[] = [];
  const rootById = new Map<string, RigCommentItem>();
  const orphanReplies: CommentRow[] = [];

  for (const r of rows.results ?? []) {
    if (!r.parent_id) {
      const item = toCommentItem(r);
      roots.push(item);
      rootById.set(item.id, item);
    } else {
      const parent = rootById.get(r.parent_id);
      if (parent) {
        parent.replies.push(toCommentItem(r));
      } else {
        orphanReplies.push(r);
      }
    }
  }

  for (const r of orphanReplies) {
    const parent = r.parent_id ? rootById.get(r.parent_id) : undefined;
    if (parent) {
      parent.replies.push(toCommentItem(r));
    } else {
      // If root comment was deleted, surface active replies cleanly at top level
      const item = toCommentItem(r);
      item.parent_id = null;
      roots.push(item);
    }
  }

  const total = (rows.results ?? []).length;
  return jsonResponse({
    rig_id: rig.id,
    total,
    items: roots,
  });
}

export async function handleCreateRigComment(
  request: Request,
  env: AppEnv,
  idOrSlug: string,
): Promise<Response> {
  const authRes = await requireAuth(request, env);
  if (!authRes.ok) return authRes.response;
  const auth = authRes.auth;

  const allowPrivate = canAccessPrivateCircle(auth.row);
  const rig = await queryRigByIdOrSlug(env, idOrSlug, auth.row.id, false, allowPrivate);
  if (!rig) {
    return errorResponse("not_found", "Rig not found.", 404);
  }

  const parsed = await readJsonBodyWithLimit(request, MAX_COMMENT_REQ_BYTES);
  if (!parsed.ok) return errorResponse(parsed.code, parsed.message, parsed.status);
  const payload = parsed.data as Record<string, unknown>;

  const body = sanitizeCommentBody(payload?.body);
  if (!body) {
    return errorResponse(
      "invalid_comment",
      `Comment must be between 1 and ${MAX_COMMENT_BODY_CHARS} characters.`,
      400,
    );
  }

  const now = Math.floor(Date.now() / 1000);
  const hourAgo = now - 3600;
  const recentRow = await env.DB.prepare(
    "SELECT COUNT(*) AS cnt FROM rig_comments WHERE author_id = ? AND created_at >= ?",
  )
    .bind(auth.row.id, hourAgo)
    .first<{ cnt: number }>();
  if (Number(recentRow?.cnt ?? 0) >= HOURLY_COMMENT_LIMIT && auth.row.is_admin !== 1) {
    return errorResponse("rate_limited", "Too many comments. Please wait a bit before posting again.", 429);
  }

  let resolvedParentId: string | null = null;
  let parentAuthorId: string | null = null;
  if (typeof payload?.parent_id === "string" && payload.parent_id.trim().length > 0) {
    const reqParentId = payload.parent_id.trim();
    if (!isValidUuid(reqParentId)) {
      return errorResponse("invalid_parent", "Parent comment not found.", 400);
    }
    const parentRow = await env.DB.prepare(
      "SELECT id, rig_id, author_id, parent_id, status FROM rig_comments WHERE id = ? LIMIT 1",
    )
      .bind(reqParentId)
      .first<{ id: string; rig_id: string; author_id: string; parent_id: string | null; status: string }>();
    if (!parentRow || parentRow.rig_id !== rig.id || parentRow.status !== "active") {
      return errorResponse("invalid_parent", "Parent comment not found.", 404);
    }
    // Keep threads cleanly 1-level deep (normalize reply-to-reply onto the root comment)
    resolvedParentId = parentRow.parent_id ?? parentRow.id;
    parentAuthorId = parentRow.author_id;
  }

  const commentId = crypto.randomUUID();
  const statements: D1PreparedStatement[] = [
    env.DB.prepare(
      `INSERT INTO rig_comments (id, rig_id, author_id, parent_id, body, status, created_at)
       VALUES (?, ?, ?, ?, ?, 'active', ?)`,
    ).bind(commentId, rig.id, auth.row.id, resolvedParentId, body, now),
    env.DB.prepare(
      "UPDATE rigs SET comments_count = comments_count + 1 WHERE id = ?",
    ).bind(rig.id),
  ];

  // Notify parent comment author on reply, and notify rig author (deduplicated, never self)
  const notified = new Set<string>();
  if (resolvedParentId && parentAuthorId && parentAuthorId !== auth.row.id) {
    notified.add(parentAuthorId);
    statements.push(
      env.DB.prepare(
        `INSERT INTO notifications (id, recipient_id, actor_id, type, rig_id, comment_id, read_at, created_at)
         VALUES (?, ?, ?, 'reply', ?, ?, NULL, ?)`,
      ).bind(crypto.randomUUID(), parentAuthorId, auth.row.id, rig.id, commentId, now),
    );
  }
  if (rig.author_id !== auth.row.id && !notified.has(rig.author_id)) {
    statements.push(
      env.DB.prepare(
        `INSERT INTO notifications (id, recipient_id, actor_id, type, rig_id, comment_id, read_at, created_at)
         VALUES (?, ?, ?, 'comment', ?, ?, NULL, ?)`,
      ).bind(crypto.randomUUID(), rig.author_id, auth.row.id, rig.id, commentId, now),
    );
  }

  await env.DB.batch(statements);

  const countRow = await env.DB.prepare("SELECT comments_count FROM rigs WHERE id = ?")
    .bind(rig.id)
    .first<{ comments_count: number }>();

  const comment: RigCommentItem = {
    id: commentId,
    rig_id: rig.id,
    parent_id: resolvedParentId,
    body,
    author: {
      id: auth.row.id,
      handle: auth.row.handle,
      display_name: auth.row.display_name,
      avatar_url: auth.row.avatar_url,
      is_verified: auth.row.is_verified === 1,
    },
    created_at: now,
    replies: [],
  };

  return jsonResponse(
    {
      comment,
      comments_count: Number(countRow?.comments_count ?? (rig.comments_count ?? 0) + 1),
    },
    201,
  );
}

export async function handleDeleteRigComment(
  request: Request,
  env: AppEnv,
  idOrSlug: string,
  commentId: string,
): Promise<Response> {
  const authRes = await requireAuth(request, env);
  if (!authRes.ok) return authRes.response;
  const auth = authRes.auth;

  const allowPrivate = canAccessPrivateCircle(auth.row);
  const rig = await queryRigByIdOrSlug(env, idOrSlug, auth.row.id, false, allowPrivate);
  if (!rig) {
    return errorResponse("not_found", "Rig not found.", 404);
  }
  if (!isValidUuid(commentId)) {
    return errorResponse("not_found", "Comment not found.", 404);
  }

  const commentRow = await env.DB.prepare(
    "SELECT id, rig_id, author_id, status FROM rig_comments WHERE id = ? AND rig_id = ? LIMIT 1",
  )
    .bind(commentId, rig.id)
    .first<{ id: string; rig_id: string; author_id: string; status: string }>();

  if (!commentRow || commentRow.status !== "active") {
    return errorResponse("not_found", "Comment not found.", 404);
  }

  const canDelete =
    commentRow.author_id === auth.row.id ||
    rig.author_id === auth.row.id ||
    auth.row.is_admin === 1;
  if (!canDelete) {
    return errorResponse("forbidden", "You do not have permission to delete this comment.", 403);
  }

  await env.DB.batch([
    env.DB.prepare("UPDATE rig_comments SET status = 'deleted' WHERE id = ?").bind(commentId),
    env.DB.prepare("DELETE FROM notifications WHERE comment_id = ?").bind(commentId),
    env.DB.prepare(
      `UPDATE rigs
       SET comments_count = (
         SELECT COUNT(*) FROM rig_comments rc
         JOIN users u ON u.id = rc.author_id
         WHERE rc.rig_id = rigs.id AND rc.status = 'active' AND u.is_banned = 0
       )
       WHERE id = ?`,
    ).bind(rig.id),
  ]);

  const countRow = await env.DB.prepare("SELECT comments_count FROM rigs WHERE id = ?")
    .bind(rig.id)
    .first<{ comments_count: number }>();

  return jsonResponse({
    ok: true,
    comments_count: Number(countRow?.comments_count ?? 0),
  });
}

async function queryUnreadCount(env: AppEnv, userId: string, allowPrivate: boolean): Promise<number> {
  const visClause = allowPrivate ? "1 = 1" : "r.visibility = 'public'";
  const row = await env.DB.prepare(
    `SELECT COUNT(*) AS cnt
     FROM notifications n
     JOIN rigs r ON r.id = n.rig_id
     JOIN rig_comments c ON c.id = n.comment_id
     JOIN users a ON a.id = n.actor_id
     WHERE n.recipient_id = ?
       AND n.read_at IS NULL
       AND r.status = 'active'
       AND c.status = 'active'
       AND a.is_banned = 0
       AND ${visClause}`,
  )
    .bind(userId)
    .first<{ cnt: number }>();
  return Number(row?.cnt ?? 0);
}

export async function handleListNotifications(request: Request, env: AppEnv): Promise<Response> {
  const authRes = await requireAuth(request, env);
  if (!authRes.ok) return authRes.response;
  const auth = authRes.auth;

  const url = new URL(request.url);
  const limit = parseQueryInt(url.searchParams.get("limit"), 30, 1, 50);
  const allowPrivate = canAccessPrivateCircle(auth.row);
  const visClause = allowPrivate ? "1 = 1" : "r.visibility = 'public'";

  const rows = await env.DB.prepare(
    `SELECT
      n.id, n.type, n.rig_id, n.comment_id, n.read_at, n.created_at,
      r.slug AS rig_slug,
      r.title AS rig_title,
      r.category AS rig_category,
      r.visibility AS rig_visibility,
      c.body AS comment_body,
      a.id AS actor_id,
      a.handle AS actor_handle,
      a.display_name AS actor_display_name,
      a.avatar_url AS actor_avatar_url,
      a.is_verified AS actor_is_verified
     FROM notifications n
     JOIN rigs r ON r.id = n.rig_id
     JOIN rig_comments c ON c.id = n.comment_id
     JOIN users a ON a.id = n.actor_id
     WHERE n.recipient_id = ?
       AND r.status = 'active'
       AND c.status = 'active'
       AND a.is_banned = 0
       AND ${visClause}
     ORDER BY n.created_at DESC
     LIMIT ?`,
  )
    .bind(auth.row.id, limit)
    .all<NotificationRow>();

  const items: NotificationItem[] = (rows.results ?? []).map((row) => ({
    id: row.id,
    type: row.type,
    rig_id: row.rig_id,
    rig_slug: row.rig_slug,
    rig_title: row.rig_title,
    rig_category: row.rig_category,
    rig_visibility: row.rig_visibility === "private" ? "private" : "public",
    comment_id: row.comment_id,
    comment_snippet: makeSnippet(row.comment_body),
    actor: {
      id: row.actor_id,
      handle: row.actor_handle,
      display_name: row.actor_display_name,
      avatar_url: row.actor_avatar_url,
      is_verified: row.actor_is_verified === 1,
    },
    is_read: row.read_at !== null,
    created_at: row.created_at,
  }));

  const unreadCount = await queryUnreadCount(env, auth.row.id, allowPrivate);
  return jsonResponse({
    unread_count: unreadCount,
    items,
  });
}

export async function handleMarkNotificationsRead(request: Request, env: AppEnv): Promise<Response> {
  const authRes = await requireAuth(request, env);
  if (!authRes.ok) return authRes.response;
  const auth = authRes.auth;

  const parsed = await readJsonBodyWithLimit(request, 8 * 1024);
  if (!parsed.ok) return errorResponse(parsed.code, parsed.message, parsed.status);
  const payload = parsed.data as Record<string, unknown>;
  const now = Math.floor(Date.now() / 1000);

  if (payload?.all === true) {
    await env.DB.prepare(
      "UPDATE notifications SET read_at = ? WHERE recipient_id = ? AND read_at IS NULL",
    )
      .bind(now, auth.row.id)
      .run();
  } else if (typeof payload?.id === "string" && isValidUuid(payload.id.trim())) {
    await env.DB.prepare(
      "UPDATE notifications SET read_at = ? WHERE id = ? AND recipient_id = ? AND read_at IS NULL",
    )
      .bind(now, payload.id.trim(), auth.row.id)
      .run();
  } else {
    return errorResponse("invalid_request", "Provide notification id or all=true.", 400);
  }

  const allowPrivate = canAccessPrivateCircle(auth.row);
  const unreadCount = await queryUnreadCount(env, auth.row.id, allowPrivate);
  return jsonResponse({
    ok: true,
    unread_count: unreadCount,
  });
}
