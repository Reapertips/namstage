import {
  handleAuthStart,
  handleEmailCodeSend,
  handleEmailCodeVerify,
  handleFinishHandle,
  handleGetMe,
  handleGoogleCallback,
  handleGoogleStart,
  handleLogout,
  handlePatchMe,
  handleRefreshToken,
  handleTokenExchange,
  toPublicUser,
} from "./auth";
import {
  handleAcceptInviteAuthenticated,
  handleAdminCreateInvite,
  handleAdminListCircle,
  handleAdminRevokeInvite,
  handleAdminSetCircleMember,
  handleGetInvitePage,
  handleInviteSendCode,
  handleInviteVerifyCode,
} from "./circle";
import {
  handleCreateRigComment,
  handleDeleteRigComment,
  handleListNotifications,
  handleListRigComments,
  handleMarkNotificationsRead,
} from "./comments";
import { CORS_HEADERS, errorResponse, htmlResponse, jsonResponse } from "./http";
import { renderNotFoundPage, renderProfilePage, renderRigPage, renderTermsPage } from "./pages";
import {
  formatRigDetail,
  handleAddFavorite,
  handleAdminFeatureRig,
  handleCreateRig,
  handleDeleteRig,
  handleGetAvatarMedia,
  handleGetBoardMedia,
  handleGetPrivateBoard,
  handleGetRig,
  handleGetRigBundle,
  handleGetUserProfile,
  handleListRigs,
  handleRecordDownload,
  handleRemoveFavorite,
  handleReportRig,
  handleUpdateRig,
  handleUploadAvatar,
  queryRigByIdOrSlug,
  queryUserProfile,
} from "./rigs";
import type { AppEnv } from "./types";
import { parseQueryInt } from "./validators";

function decodeSegment(seg: string): string {
  try {
    return decodeURIComponent(seg);
  } catch {
    return seg;
  }
}

async function routeRequest(
  request: Request,
  env: AppEnv,
  ctx: ExecutionContext,
): Promise<Response> {
  const url = new URL(request.url);
  const path = url.pathname;
  const rawMethod = request.method.toUpperCase();
  const isHead = rawMethod === "HEAD";
  const allowHead = isHead && !path.startsWith("/v1/auth/");
  const method = allowHead ? "GET" : rawMethod;

  if (method === "OPTIONS" && (path.startsWith("/v1/") || path.startsWith("/media/"))) {
    return new Response(null, { status: 204, headers: CORS_HEADERS });
  }

  // Health check
  if (method === "GET" && (path === "/health" || path === "/v1/health")) {
    return jsonResponse({ ok: true, service: "namstage-community-api" });
  }

  // R2 validated board & avatar PNG media
  if (method === "GET" && path.startsWith("/media/boards/")) {
    const filename = decodeSegment(path.slice("/media/boards/".length));
    return handleGetBoardMedia(env, filename);
  }
  if (method === "GET" && path.startsWith("/media/avatars/")) {
    const filename = decodeSegment(path.slice("/media/avatars/".length));
    return handleGetAvatarMedia(env, filename);
  }

  // Private invite pages (noindex, 404 unless invite is active)
  const inviteVerifyMatch = path.match(/^\/invite\/([^/]+)\/verify$/);
  if (inviteVerifyMatch?.[1] && method === "POST") {
    return handleInviteVerifyCode(request, env, decodeSegment(inviteVerifyMatch[1]));
  }
  const inviteSendMatch = path.match(/^\/invite\/([^/]+)\/send-code$/);
  if (inviteSendMatch?.[1] && method === "POST") {
    return handleInviteSendCode(request, env, decodeSegment(inviteSendMatch[1]));
  }
  const invitePageMatch = path.match(/^\/invite\/([^/]+)\/?$/);
  if (invitePageMatch?.[1] && method === "GET") {
    return handleGetInvitePage(env, decodeSegment(invitePageMatch[1]));
  }

  // Public web pages (namstage.com/terms, /rigs/:slug, /@:handle)
  if (method === "GET" && (path === "/terms" || path === "/terms/")) {
    return htmlResponse(renderTermsPage(env.APP_ORIGIN));
  }

  if (method === "GET" && path.startsWith("/rigs/")) {
    const slug = decodeSegment(path.slice("/rigs/".length).replace(/\/+$/, ""));
    if (!slug || slug.includes("/")) {
      return htmlResponse(renderNotFoundPage("Rig not found.", env.APP_ORIGIN), 404);
    }
    const row = await queryRigByIdOrSlug(env, slug, null, false);
    if (!row) {
      return htmlResponse(
        renderNotFoundPage("This rig does not exist or has been removed.", env.APP_ORIGIN),
        404,
      );
    }
    return htmlResponse(renderRigPage(formatRigDetail(row, env.API_ORIGIN), env.APP_ORIGIN));
  }

  if (method === "GET" && path.startsWith("/@")) {
    const handle = decodeSegment(path.slice(2).replace(/\/+$/, ""));
    if (!handle || handle.includes("/")) {
      return htmlResponse(renderNotFoundPage("Profile not found.", env.APP_ORIGIN), 404);
    }
    const page = parseQueryInt(url.searchParams.get("page"), 1, 1, 1000);
    const pageSize = 24;
    const profile = await queryUserProfile(env, handle, page, pageSize, null);
    if (!profile) {
      return htmlResponse(
        renderNotFoundPage(`Creator @${handle} was not found.`, env.APP_ORIGIN),
        404,
      );
    }
    return htmlResponse(
      renderProfilePage({
        user: toPublicUser(profile.user),
        rigs: profile.items,
        stats: profile.stats,
        page,
        pageSize,
        total: profile.total,
        appOrigin: env.APP_ORIGIN,
      }),
    );
  }

  // Auth routes
  if (path === "/v1/auth/start" && method === "GET") return handleAuthStart(request, env);
  if (path === "/v1/auth/email/send" && method === "POST") return handleEmailCodeSend(request, env);
  if (path === "/v1/auth/email/verify" && method === "POST") return handleEmailCodeVerify(request, env);
  if (path === "/v1/auth/google" && method === "GET") return handleGoogleStart(request, env);
  if (path === "/v1/auth/google/callback" && method === "GET") return handleGoogleCallback(request, env);
  if (path === "/v1/auth/handle" && method === "POST") return handleFinishHandle(request, env);
  if (path === "/v1/auth/token" && method === "POST") return handleTokenExchange(request, env);
  if (path === "/v1/auth/refresh" && method === "POST") return handleRefreshToken(request, env);
  if (path === "/v1/auth/logout" && method === "POST") return handleLogout(request, env);

  // Current user
  if (path === "/v1/me" && method === "GET") return handleGetMe(request, env);
  if (path === "/v1/me" && method === "PATCH") return handlePatchMe(request, env);
  if (path === "/v1/me/avatar" && method === "POST") return handleUploadAvatar(request, env);

  // Public user profile API
  const userMatch = path.match(/^\/v1\/users\/([^/]+)$/);
  if (userMatch?.[1] && method === "GET") {
    return handleGetUserProfile(request, env, decodeSegment(userMatch[1]));
  }

  // Rigs collection
  if (path === "/v1/rigs" && method === "GET") return handleListRigs(request, env);
  if (path === "/v1/rigs" && method === "POST") return handleCreateRig(request, env);

  // Private circle invite acceptance + admin management
  if (path === "/v1/circle/invites/accept" && method === "POST") {
    return handleAcceptInviteAuthenticated(request, env);
  }
  if (path === "/v1/admin/circle" && method === "GET") {
    return handleAdminListCircle(request, env);
  }
  if (path === "/v1/admin/circle/invites" && method === "POST") {
    return handleAdminCreateInvite(request, env);
  }
  const revokeInviteMatch = path.match(/^\/v1\/admin\/circle\/invites\/([^/]+)$/);
  if (revokeInviteMatch?.[1] && method === "DELETE") {
    return handleAdminRevokeInvite(request, env, decodeSegment(revokeInviteMatch[1]));
  }
  if (path === "/v1/admin/circle/members" && method === "POST") {
    return handleAdminSetCircleMember(request, env);
  }

  // Admin feature toggle
  const featureMatch = path.match(/^\/v1\/admin\/rigs\/([^/]+)\/feature$/);
  if (featureMatch?.[1] && method === "POST") {
    return handleAdminFeatureRig(request, env, decodeSegment(featureMatch[1]));
  }

  // Notifications
  if (path === "/v1/notifications" && method === "GET") {
    return handleListNotifications(request, env);
  }
  if (path === "/v1/notifications/read" && method === "POST") {
    return handleMarkNotificationsRead(request, env);
  }

  // Rig comments (public + private circle)
  const commentItemMatch = path.match(/^\/v1\/rigs\/([^/]+)\/comments\/([^/]+)$/);
  if (commentItemMatch?.[1] && commentItemMatch?.[2] && method === "DELETE") {
    return handleDeleteRigComment(
      request,
      env,
      decodeSegment(commentItemMatch[1]),
      decodeSegment(commentItemMatch[2]),
    );
  }

  const commentsMatch = path.match(/^\/v1\/rigs\/([^/]+)\/comments$/);
  if (commentsMatch?.[1]) {
    const id = decodeSegment(commentsMatch[1]);
    if (method === "GET") return handleListRigComments(request, env, id);
    if (method === "POST") return handleCreateRigComment(request, env, id);
  }

  // Rig actions
  const downloadMatch = path.match(/^\/v1\/rigs\/([^/]+)\/download$/);
  if (downloadMatch?.[1] && method === "POST") {
    return handleRecordDownload(request, env, decodeSegment(downloadMatch[1]));
  }

  const favMatch = path.match(/^\/v1\/rigs\/([^/]+)\/favorite$/);
  if (favMatch?.[1]) {
    const id = decodeSegment(favMatch[1]);
    if (method === "PUT") return handleAddFavorite(request, env, id);
    if (method === "DELETE") return handleRemoveFavorite(request, env, id);
  }

  const reportMatch = path.match(/^\/v1\/rigs\/([^/]+)\/report$/);
  if (reportMatch?.[1] && method === "POST") {
    return handleReportRig(request, env, ctx, decodeSegment(reportMatch[1]));
  }

  const bundleMatch = path.match(/^\/v1\/rigs\/([^/]+)\/bundle$/);
  if (bundleMatch?.[1] && method === "GET") {
    return handleGetRigBundle(request, env, decodeSegment(bundleMatch[1]));
  }

  const privateBoardMatch = path.match(/^\/v1\/rigs\/([^/]+)\/board$/);
  if (privateBoardMatch?.[1] && method === "GET") {
    return handleGetPrivateBoard(request, env, decodeSegment(privateBoardMatch[1]));
  }

  // Single rig GET / PATCH / DELETE
  const rigMatch = path.match(/^\/v1\/rigs\/([^/]+)$/);
  if (rigMatch?.[1]) {
    const idOrSlug = decodeSegment(rigMatch[1]);
    if (method === "GET") return handleGetRig(request, env, idOrSlug);
    if (method === "PATCH") return handleUpdateRig(request, env, idOrSlug);
    if (method === "DELETE") return handleDeleteRig(request, env, idOrSlug);
  }

  return errorResponse("not_found", "Route not found.", 404);
}

export default {
  async fetch(request: Request, env: Env, ctx: ExecutionContext): Promise<Response> {
    const url = new URL(request.url);
    const startMs = Date.now();
    try {
      const response = await routeRequest(request, env as AppEnv, ctx);
      const finalResponse =
        request.method.toUpperCase() === "HEAD"
          ? new Response(null, { status: response.status, statusText: response.statusText, headers: response.headers })
          : response;
      console.log(
        JSON.stringify({
          message: "request",
          method: request.method,
          path: url.pathname,
          status: finalResponse.status,
          duration_ms: Date.now() - startMs,
        }),
      );
      return finalResponse;
    } catch (err) {
      console.error(
        JSON.stringify({
          message: "unhandled_error",
          method: request.method,
          path: url.pathname,
          error: err instanceof Error ? err.message : String(err),
        }),
      );
      return errorResponse("internal_error", "Internal server error.", 500);
    }
  },
} satisfies ExportedHandler<Env>;
