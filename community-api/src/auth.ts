import { z } from "zod";
import {
  REFRESH_TOKEN_TTL_SEC,
  hashWithPepper,
  randomSixDigitCode,
  randomToken,
  sha256Base64Url,
  sha256Hex,
  signAccessToken,
  timingSafeEqualStrings,
  verifyAccessToken,
} from "./crypto";
import {
  errorResponse,
  getClientIp,
  getClientIpHash,
  htmlResponse,
  jsonResponse,
  parseBearerToken,
  readBodyTextWithLimit,
  readJsonBodyWithLimit,
  redirectResponse,
} from "./http";
import { renderAuthPage } from "./pages";
import type { AppEnv, AuthenticatedUser, PrivateUser, PublicUser, UserRow } from "./types";
import {
  BioSchema,
  DisplayNameSchema,
  HandleSchema,
  InstagramUrlSchema,
  RESERVED_HANDLES,
  WebsiteUrlSchema,
  YoutubeUrlSchema,
  isValidEmail,
  validateLoopbackRedirectUri,
  validatePkceChallenge,
  validatePkceVerifier,
} from "./validators";

const FLOW_TTL_SEC = 15 * 60;
const AUTH_CODE_TTL_SEC = 5 * 60;
const EMAIL_CODE_TTL_SEC = 10 * 60;
const EMAIL_CODE_MAX_ATTEMPTS = 5;
const EMAIL_CODE_RATE_LIMIT_PER_HOUR = 5;
const MAX_AUTH_BODY_BYTES = 16 * 1024;

interface AuthFlowRow {
  id: string;
  redirect_uri: string;
  code_challenge: string;
  state: string;
  csrf_hash: string;
  oauth_state_hash: string | null;
  verified_email: string | null;
  verified_name: string | null;
  verified_avatar_url: string | null;
  user_id: string | null;
  auth_code_hash: string | null;
  auth_code_expires_at: number | null;
  created_at: number;
  expires_at: number;
  used_at: number | null;
}

interface EmailCodeRow {
  id: string;
  email: string;
  code_hash: string;
  pkce_challenge: string;
  redirect_uri: string;
  attempts: number;
  ip_hash: string;
  created_at: number;
  expires_at: number;
  used_at: number | null;
}

export function getJwtSecret(env: AppEnv): string {
  if (!env.JWT_SECRET || env.JWT_SECRET.length < 16) {
    throw new Error("JWT_SECRET is not configured");
  }
  return env.JWT_SECRET;
}

export function getPepper(env: AppEnv): string {
  if (!env.EMAIL_HASH_PEPPER) {
    throw new Error("EMAIL_HASH_PEPPER is not configured");
  }
  return env.EMAIL_HASH_PEPPER;
}

export function toPublicUser(row: UserRow): PublicUser {
  return {
    id: row.id,
    handle: row.handle,
    display_name: row.display_name,
    avatar_url: row.avatar_url,
    bio: row.bio,
    website_url: row.website_url,
    youtube_url: row.youtube_url ?? "",
    instagram_url: row.instagram_url ?? "",
    is_verified: row.is_verified === 1,
    is_admin: row.is_admin === 1,
    created_at: row.created_at,
  };
}

export function canAccessPrivateCircle(row: UserRow | null | undefined): boolean {
  if (!row || row.is_banned === 1) return false;
  return row.in_private_circle === 1 || row.is_admin === 1;
}

export function toPrivateUser(row: UserRow): PrivateUser {
  return {
    ...toPublicUser(row),
    email: row.email,
    in_private_circle: canAccessPrivateCircle(row),
  };
}

export async function optionalAuth(request: Request, env: AppEnv): Promise<AuthenticatedUser | null> {
  const bearer = parseBearerToken(request);
  if (!bearer) return null;
  const payload = await verifyAccessToken(bearer, getJwtSecret(env));
  if (!payload) return null;
  const row = await env.DB.prepare(
    "SELECT id, handle, display_name, email_hash, email, avatar_url, bio, website_url, youtube_url, instagram_url, is_verified, is_admin, is_banned, in_private_circle, created_at FROM users WHERE id = ?",
  )
    .bind(payload.sub)
    .first<UserRow>();
  if (!row || row.is_banned === 1) return null;
  return { row, token: payload };
}

export async function requireAuth(
  request: Request,
  env: AppEnv,
): Promise<{ ok: true; auth: AuthenticatedUser } | { ok: false; response: Response }> {
  const auth = await optionalAuth(request, env);
  if (!auth) {
    return {
      ok: false,
      response: errorResponse("unauthorized", "Authentication required.", 401),
    };
  }
  return { ok: true, auth };
}

function suggestHandleFromEmailOrName(email: string, displayName?: string | null): string {
  const raw = (displayName && displayName.trim()) || email.split("@")[0] || "player";
  let cleaned = raw
    .toLowerCase()
    .normalize("NFKD")
    .replace(/[\u0300-\u036f]/g, "")
    .replace(/[^a-z0-9_-]+/g, "")
    .slice(0, 20);
  if (cleaned.length < 3) {
    cleaned = `player${cleaned}`;
  }
  cleaned = cleaned.replace(/^[^a-z0-9]+/, "").replace(/[^a-z0-9]+$/, "");
  if (cleaned.length < 3 || RESERVED_HANDLES.has(cleaned)) {
    cleaned = RESERVED_HANDLES.has(cleaned) ? `${cleaned.slice(0, 14)}-user` : "namstage-user";
  }
  return cleaned;
}

function sanitizeGoogleAvatarUrl(raw: string | undefined): string {
  const pictureUrl = (raw ?? "").trim().slice(0, 300);
  if (!pictureUrl.startsWith("https://")) return "";
  try {
    const pu = new URL(pictureUrl);
    if (pu.protocol === "https:" && pu.hostname.endsWith(".googleusercontent.com")) {
      return pictureUrl;
    }
  } catch {
    // ignore malformed URL
  }
  return "";
}

function authErrorHtml(env: AppEnv, message: string, status = 400): Response {
  return htmlResponse(
    renderAuthPage({
      flowId: "",
      csrfToken: "",
      turnstileSiteKey: "",
      googleEnabled: false,
      appOrigin: env.APP_ORIGIN,
      initialStep: "error",
      initialError: message,
    }),
    status,
    { "Cache-Control": "no-store" },
  );
}

async function verifyTurnstile(token: string, request: Request, env: AppEnv): Promise<boolean> {
  if (!env.TURNSTILE_SECRET_KEY) {
    return env.AUTH_DEV_MODE === "true";
  }
  if (!token || token.length > 4096) {
    return false;
  }
  const form = new URLSearchParams();
  form.set("secret", env.TURNSTILE_SECRET_KEY);
  form.set("response", token);
  form.set("remoteip", getClientIp(request));

  const res = await fetch("https://challenges.cloudflare.com/turnstile/v0/siteverify", {
    method: "POST",
    body: form,
  });
  if (!res.ok) return false;
  const data = (await res.json()) as { success?: boolean };
  return data.success === true;
}

export async function sendEmailCode(
  env: AppEnv,
  toEmail: string,
  code: string,
): Promise<{ ok: true; devCode?: string } | { ok: false; message: string }> {
  if (!env.RESEND_API_KEY) {
    if (env.AUTH_DEV_MODE === "true") {
      return { ok: true, devCode: code };
    }
    return { ok: false, message: "Email delivery is not configured." };
  }
  const html = `<div style="font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#131316;color:#F3F1EA;padding:28px;border-radius:10px;max-width:420px;">
    <h2 style="margin:0 0 8px;font-size:18px;font-weight:600;">NamStage sign-in code</h2>
    <p style="margin:0 0 18px;color:#9C9A91;font-size:14px;">Enter this one-time code to finish signing in. It expires in 10 minutes.</p>
    <div style="font-family:ui-monospace,Menlo,monospace;font-size:28px;letter-spacing:0.25em;padding:12px 16px;background:#22211F;border:1px solid #363532;border-radius:8px;text-align:center;">${code}</div>
    <p style="margin:18px 0 0;color:#6F6D66;font-size:12px;">If you did not request this code, you can ignore this email.</p>
  </div>`;
  const res = await fetch("https://api.resend.com/emails", {
    method: "POST",
    headers: {
      Authorization: `Bearer ${env.RESEND_API_KEY}`,
      "Content-Type": "application/json",
    },
    body: JSON.stringify({
      from: env.EMAIL_FROM || "NamStage <auth@namstage.com>",
      to: [toEmail],
      subject: `${code} is your NamStage sign-in code`,
      html,
      text: `Your NamStage sign-in code is ${code}. It expires in 10 minutes.`,
    }),
  });
  if (!res.ok) {
    console.error(JSON.stringify({ message: "resend_email_failed", status: res.status }));
    return { ok: false, message: "Could not send verification email." };
  }
  return { ok: true };
}

async function issueAuthCodeForFlow(
  env: AppEnv,
  flow: AuthFlowRow,
  userId: string,
): Promise<string | null> {
  const now = Math.floor(Date.now() / 1000);
  const authCode = randomToken(32);
  const authCodeHash = await sha256Hex(authCode);
  const upd = await env.DB.prepare(
    "UPDATE auth_flows SET user_id = ?, auth_code_hash = ?, auth_code_expires_at = ?, oauth_state_hash = NULL, verified_email = NULL WHERE id = ? AND used_at IS NULL AND auth_code_hash IS NULL",
  )
    .bind(userId, authCodeHash, now + AUTH_CODE_TTL_SEC, flow.id)
    .run();
  if ((upd.meta.changes ?? 0) !== 1) {
    return null;
  }

  const redirectUrl = new URL(flow.redirect_uri);
  redirectUrl.searchParams.set("code", authCode);
  redirectUrl.searchParams.set("state", flow.state);
  return redirectUrl.toString();
}

async function createSessionTokens(
  env: AppEnv,
  user: UserRow,
): Promise<{
  access_token: string;
  refresh_token: string;
  token_type: "Bearer";
  expires_in: number;
  user: PrivateUser;
}> {
  const now = Math.floor(Date.now() / 1000);
  const jwt = await signAccessToken(
    { id: user.id, handle: user.handle, is_admin: user.is_admin === 1 },
    getJwtSecret(env),
    now,
  );
  const refreshToken = randomToken(40);
  const refreshHash = await sha256Hex(refreshToken);
  const sessionId = crypto.randomUUID();
  await env.DB.prepare(
    "INSERT INTO sessions (id, user_id, refresh_token_hash, expires_at, created_at, revoked_at) VALUES (?, ?, ?, ?, ?, NULL)",
  )
    .bind(sessionId, user.id, refreshHash, now + REFRESH_TOKEN_TTL_SEC, now)
    .run();

  return {
    access_token: jwt.token,
    refresh_token: refreshToken,
    token_type: "Bearer",
    expires_in: jwt.expires_in,
    user: toPrivateUser(user),
  };
}

async function parseJsonOrForm(
  request: Request,
): Promise<{ ok: true; data: Record<string, unknown> } | { ok: false; response: Response }> {
  const ct = (request.headers.get("Content-Type") || "").toLowerCase();
  if (ct.includes("application/x-www-form-urlencoded")) {
    const read = await readBodyTextWithLimit(request, MAX_AUTH_BODY_BYTES);
    if (!read.ok) {
      return {
        ok: false,
        response: errorResponse("payload_too_large", "Request body is too large.", 413),
      };
    }
    const params = new URLSearchParams(read.text);
    const out: Record<string, unknown> = {};
    params.forEach((v, k) => {
      out[k] = v;
    });
    return { ok: true, data: out };
  }
  const parsed = await readJsonBodyWithLimit(request, MAX_AUTH_BODY_BYTES);
  if (!parsed.ok) {
    return {
      ok: false,
      response: errorResponse(parsed.code, parsed.message, parsed.status),
    };
  }
  if (typeof parsed.data !== "object" || parsed.data === null || Array.isArray(parsed.data)) {
    return {
      ok: false,
      response: errorResponse("invalid_body", "Request body must be a JSON object.", 400),
    };
  }
  return { ok: true, data: parsed.data as Record<string, unknown> };
}

async function loadValidFlow(
  env: AppEnv,
  flowId: string,
  csrfToken: string,
): Promise<{ ok: true; flow: AuthFlowRow } | { ok: false; response: Response }> {
  const now = Math.floor(Date.now() / 1000);
  const flow = await env.DB.prepare("SELECT * FROM auth_flows WHERE id = ?")
    .bind(flowId)
    .first<AuthFlowRow>();
  if (!flow || flow.used_at !== null || flow.expires_at <= now) {
    return {
      ok: false,
      response: errorResponse("flow_expired", "Sign-in session expired. Start again from NamStage.", 400),
    };
  }
  const expectedHash = flow.csrf_hash;
  const providedHash = await sha256Hex(csrfToken);
  if (!(await timingSafeEqualStrings(providedHash, expectedHash))) {
    return {
      ok: false,
      response: errorResponse("invalid_csrf", "Security check failed. Refresh and try again.", 403),
    };
  }
  return { ok: true, flow };
}

export async function handleAuthStart(request: Request, env: AppEnv): Promise<Response> {
  const url = new URL(request.url);
  const redirectUriRaw = url.searchParams.get("redirect_uri") ?? "";
  const codeChallenge = url.searchParams.get("code_challenge") ?? "";
  const method = url.searchParams.get("code_challenge_method") ?? "S256";
  const state = url.searchParams.get("state") ?? "";

  const redirectUri = validateLoopbackRedirectUri(redirectUriRaw);
  if (!redirectUri) {
    return errorResponse(
      "invalid_redirect_uri",
      "redirect_uri must be http://127.0.0.1:<port>/callback.",
      400,
    );
  }
  if (method !== "S256" || !validatePkceChallenge(codeChallenge)) {
    return errorResponse(
      "invalid_pkce",
      "Valid S256 code_challenge is required.",
      400,
    );
  }
  if (!state || state.length > 128) {
    return errorResponse("invalid_state", "state parameter is required (1 to 128 chars).", 400);
  }

  const now = Math.floor(Date.now() / 1000);
  const flowId = crypto.randomUUID();
  const csrfToken = randomToken(24);
  const csrfHash = await sha256Hex(csrfToken);

  await env.DB.prepare(
    "INSERT INTO auth_flows (id, redirect_uri, code_challenge, state, csrf_hash, created_at, expires_at) VALUES (?, ?, ?, ?, ?, ?, ?)",
  )
    .bind(flowId, redirectUri, codeChallenge, state, csrfHash, now, now + FLOW_TTL_SEC)
    .run();

  const html = renderAuthPage({
    flowId,
    csrfToken,
    turnstileSiteKey: env.TURNSTILE_SITE_KEY ?? "",
    googleEnabled: Boolean(env.GOOGLE_CLIENT_ID && env.GOOGLE_CLIENT_SECRET),
    appOrigin: env.APP_ORIGIN,
  });
  return htmlResponse(html, 200, { "Cache-Control": "no-store" });
}

const EmailSendSchema = z.object({
  flow_id: z.string().uuid(),
  csrf_token: z.string().min(10).max(200),
  email: z.string().trim().toLowerCase().max(254),
  turnstile_token: z.string().max(4096).optional().default(""),
});

export async function handleEmailCodeSend(request: Request, env: AppEnv): Promise<Response> {
  const body = await readJsonBodyWithLimit(request, MAX_AUTH_BODY_BYTES);
  if (!body.ok) {
    return errorResponse(body.code, body.message, body.status);
  }
  const parsed = EmailSendSchema.safeParse(body.data);
  if (!parsed.success) {
    const firstPath = parsed.error.issues[0]?.path[0];
    if (firstPath === "flow_id" || firstPath === "csrf_token") {
      return errorResponse(
        "invalid_flow",
        "Sign-in session expired or invalid. Start again from NamStage.",
        400,
      );
    }
    return errorResponse("invalid_email", "Please enter a valid email address.", 400);
  }
  if (!isValidEmail(parsed.data.email)) {
    return errorResponse("invalid_email", "Please enter a valid email address.", 400);
  }

  const flowCheck = await loadValidFlow(env, parsed.data.flow_id, parsed.data.csrf_token);
  if (!flowCheck.ok) return flowCheck.response;
  const { flow } = flowCheck;

  const turnstileOk = await verifyTurnstile(parsed.data.turnstile_token, request, env);
  if (!turnstileOk) {
    return errorResponse("turnstile_failed", "Human verification failed. Please retry.", 403);
  }

  const now = Math.floor(Date.now() / 1000);
  const windowStart = now - 3600;
  const ipHash = await getClientIpHash(request, getPepper(env));

  const [emailCountRow, ipCountRow] = await Promise.all([
    env.DB.prepare(
      "SELECT COUNT(*) AS cnt FROM email_codes WHERE email = ? AND created_at >= ?",
    )
      .bind(parsed.data.email, windowStart)
      .first<{ cnt: number }>(),
    env.DB.prepare(
      "SELECT COUNT(*) AS cnt FROM email_codes WHERE ip_hash = ? AND created_at >= ?",
    )
      .bind(ipHash, windowStart)
      .first<{ cnt: number }>(),
  ]);

  if ((emailCountRow?.cnt ?? 0) >= EMAIL_CODE_RATE_LIMIT_PER_HOUR) {
    return errorResponse(
      "rate_limited",
      "Too many codes requested for this email. Try again in an hour.",
      429,
    );
  }
  if ((ipCountRow?.cnt ?? 0) >= EMAIL_CODE_RATE_LIMIT_PER_HOUR) {
    return errorResponse(
      "rate_limited",
      "Too many verification codes requested from this IP. Try again in an hour.",
      429,
    );
  }

  const code = randomSixDigitCode();
  const codeHash = await hashWithPepper(`code:${parsed.data.email}:${code}`, getPepper(env));
  const codeId = crypto.randomUUID();

  // Invalidate any prior unused codes for this email/flow so only the newest code can succeed.
  await env.DB.batch([
    env.DB.prepare(
      "UPDATE email_codes SET used_at = ? WHERE email = ? AND pkce_challenge = ? AND redirect_uri = ? AND used_at IS NULL",
    ).bind(now, parsed.data.email, flow.code_challenge, flow.redirect_uri),
    env.DB.prepare(
      "INSERT INTO email_codes (id, email, code_hash, pkce_challenge, redirect_uri, attempts, ip_hash, created_at, expires_at, used_at) VALUES (?, ?, ?, ?, ?, 0, ?, ?, ?, NULL)",
    ).bind(
      codeId,
      parsed.data.email,
      codeHash,
      flow.code_challenge,
      flow.redirect_uri,
      ipHash,
      now,
      now + EMAIL_CODE_TTL_SEC,
    ),
  ]);

  const sent = await sendEmailCode(env, parsed.data.email, code);
  if (!sent.ok) {
    return errorResponse("email_send_failed", sent.message, 502);
  }

  return jsonResponse({
    ok: true,
    expires_in: EMAIL_CODE_TTL_SEC,
    ...(sent.devCode ? { dev_code: sent.devCode } : {}),
  });
}

const EmailVerifySchema = z.object({
  flow_id: z.string().uuid(),
  csrf_token: z.string().min(10).max(200),
  email: z.string().trim().toLowerCase().max(254),
  code: z.string().trim().regex(/^\d{6}$/, "Code must be 6 digits."),
});

export async function handleEmailCodeVerify(request: Request, env: AppEnv): Promise<Response> {
  const body = await readJsonBodyWithLimit(request, MAX_AUTH_BODY_BYTES);
  if (!body.ok) {
    return errorResponse(body.code, body.message, body.status);
  }
  const parsed = EmailVerifySchema.safeParse(body.data);
  if (!parsed.success) {
    return errorResponse("invalid_input", "Enter the 6-digit code sent to your email.", 400);
  }

  const flowCheck = await loadValidFlow(env, parsed.data.flow_id, parsed.data.csrf_token);
  if (!flowCheck.ok) return flowCheck.response;
  const { flow } = flowCheck;

  const now = Math.floor(Date.now() / 1000);
  const row = await env.DB.prepare(
    "SELECT * FROM email_codes WHERE email = ? AND pkce_challenge = ? AND redirect_uri = ? AND used_at IS NULL ORDER BY created_at DESC LIMIT 1",
  )
    .bind(parsed.data.email, flow.code_challenge, flow.redirect_uri)
    .first<EmailCodeRow>();

  if (!row) {
    return errorResponse("code_not_found", "Request a verification code first.", 400);
  }
  if (row.expires_at <= now) {
    return errorResponse("code_expired", "This code has expired. Request a new one.", 400);
  }
  if (row.attempts >= EMAIL_CODE_MAX_ATTEMPTS) {
    return errorResponse(
      "too_many_attempts",
      "Too many invalid attempts. Request a new verification code.",
      429,
    );
  }

  // Atomically claim one verification attempt BEFORE comparing hashes to prevent concurrent brute-force races.
  const bump = await env.DB.prepare(
    "UPDATE email_codes SET attempts = attempts + 1 WHERE id = ? AND used_at IS NULL AND expires_at > ? AND attempts < ?",
  )
    .bind(row.id, now, EMAIL_CODE_MAX_ATTEMPTS)
    .run();
  if ((bump.meta.changes ?? 0) !== 1) {
    return errorResponse(
      "too_many_attempts",
      "Too many invalid attempts. Request a new verification code.",
      429,
    );
  }

  const providedHash = await hashWithPepper(
    `code:${parsed.data.email}:${parsed.data.code}`,
    getPepper(env),
  );
  const matches = await timingSafeEqualStrings(providedHash, row.code_hash);
  if (!matches) {
    const updatedRow = await env.DB.prepare("SELECT attempts FROM email_codes WHERE id = ?")
      .bind(row.id)
      .first<{ attempts: number }>();
    const newAttempts = updatedRow?.attempts ?? row.attempts + 1;
    if (newAttempts >= EMAIL_CODE_MAX_ATTEMPTS) {
      return errorResponse(
        "too_many_attempts",
        "Too many invalid attempts. Request a new verification code.",
        429,
        { attempts_remaining: 0 },
      );
    }
    return errorResponse("invalid_code", "That code is incorrect. Please check and retry.", 400, {
      attempts_remaining: Math.max(0, EMAIL_CODE_MAX_ATTEMPTS - newAttempts),
    });
  }

  // Mark code consumed atomically
  const consume = await env.DB.prepare(
    "UPDATE email_codes SET used_at = ? WHERE id = ? AND used_at IS NULL",
  )
    .bind(now, row.id)
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    return errorResponse("code_used", "This code has already been used.", 400);
  }

  const emailHash = await hashWithPepper(`email:${parsed.data.email}`, getPepper(env));
  const existing = await env.DB.prepare("SELECT * FROM users WHERE email_hash = ?")
    .bind(emailHash)
    .first<UserRow>();

  if (existing) {
    if (existing.is_banned === 1) {
      return errorResponse("account_banned", "This account has been suspended.", 403);
    }
    const redirectUrl = await issueAuthCodeForFlow(env, flow, existing.id);
    if (!redirectUrl) {
      return errorResponse("flow_used", "This sign-in session was already completed. Retry from NamStage.", 409);
    }
    return jsonResponse({ status: "complete", redirect_url: redirectUrl });
  }

  await env.DB.prepare(
    "UPDATE auth_flows SET verified_email = ?, verified_name = ?, verified_avatar_url = '' WHERE id = ?",
  )
    .bind(parsed.data.email, parsed.data.email.split("@")[0] ?? "Player", flow.id)
    .run();

  return jsonResponse({
    status: "needs_handle",
    suggested_handle: suggestHandleFromEmailOrName(parsed.data.email),
  });
}

export async function handleGoogleStart(request: Request, env: AppEnv): Promise<Response> {
  if (!env.GOOGLE_CLIENT_ID || !env.GOOGLE_CLIENT_SECRET) {
    return errorResponse("google_not_configured", "Google sign-in is not configured.", 501);
  }
  const url = new URL(request.url);
  const flowId = url.searchParams.get("flow") ?? "";
  const now = Math.floor(Date.now() / 1000);
  const flow = await env.DB.prepare("SELECT * FROM auth_flows WHERE id = ?")
    .bind(flowId)
    .first<AuthFlowRow>();
  if (!flow || flow.used_at !== null || flow.expires_at <= now) {
    return htmlResponse(
      renderAuthPage({
        flowId: "",
        csrfToken: "",
        turnstileSiteKey: "",
        googleEnabled: false,
        appOrigin: env.APP_ORIGIN,
        initialStep: "error",
        initialError: "Sign-in session expired. Start again from NamStage.",
      }),
      400,
    );
  }

  const oauthState = randomToken(24);
  const oauthStateHash = await sha256Hex(oauthState);
  await env.DB.prepare("UPDATE auth_flows SET oauth_state_hash = ? WHERE id = ?")
    .bind(oauthStateHash, flow.id)
    .run();

  const googleAuth = new URL("https://accounts.google.com/o/oauth2/v2/auth");
  googleAuth.searchParams.set("client_id", env.GOOGLE_CLIENT_ID);
  googleAuth.searchParams.set("redirect_uri", `${env.API_ORIGIN}/v1/auth/google/callback`);
  googleAuth.searchParams.set("response_type", "code");
  googleAuth.searchParams.set("scope", "openid email profile");
  googleAuth.searchParams.set("state", oauthState);
  googleAuth.searchParams.set("prompt", "select_account");
  return redirectResponse(googleAuth.toString());
}

export async function handleGoogleCallback(request: Request, env: AppEnv): Promise<Response> {
  if (!env.GOOGLE_CLIENT_ID || !env.GOOGLE_CLIENT_SECRET) {
    return errorResponse("google_not_configured", "Google sign-in is not configured.", 501);
  }
  const url = new URL(request.url);
  const oauthCode = url.searchParams.get("code") ?? "";
  const oauthState = url.searchParams.get("state") ?? "";
  const oauthErr = url.searchParams.get("error") ?? "";

  if (oauthErr || !oauthCode || !oauthState) {
    return htmlResponse(
      renderAuthPage({
        flowId: "",
        csrfToken: "",
        turnstileSiteKey: "",
        googleEnabled: false,
        appOrigin: env.APP_ORIGIN,
        initialStep: "error",
        initialError: "Google sign-in was canceled. Close this tab and retry in NamStage.",
      }),
      400,
    );
  }

  const now = Math.floor(Date.now() / 1000);
  const stateHash = await sha256Hex(oauthState);
  const flow = await env.DB.prepare("SELECT * FROM auth_flows WHERE oauth_state_hash = ?")
    .bind(stateHash)
    .first<AuthFlowRow>();
  if (!flow || flow.used_at !== null || flow.expires_at <= now) {
    return authErrorHtml(env, "OAuth session expired or invalid. Please retry from NamStage.", 400);
  }

  // Atomically consume oauth_state_hash before calling Google token endpoint to prevent double-callback races.
  const claimState = await env.DB.prepare(
    "UPDATE auth_flows SET oauth_state_hash = NULL WHERE id = ? AND oauth_state_hash = ? AND used_at IS NULL AND expires_at > ?",
  )
    .bind(flow.id, stateHash, now)
    .run();
  if ((claimState.meta.changes ?? 0) !== 1) {
    return authErrorHtml(env, "OAuth session already used. Please retry from NamStage.", 400);
  }

  // Exchange Google code
  const tokenRes = await fetch("https://oauth2.googleapis.com/token", {
    method: "POST",
    headers: { "Content-Type": "application/x-www-form-urlencoded" },
    body: new URLSearchParams({
      code: oauthCode,
      client_id: env.GOOGLE_CLIENT_ID,
      client_secret: env.GOOGLE_CLIENT_SECRET,
      redirect_uri: `${env.API_ORIGIN}/v1/auth/google/callback`,
      grant_type: "authorization_code",
    }),
  });
  if (!tokenRes.ok) {
    return authErrorHtml(env, "Could not complete Google sign-in. Please retry.", 400);
  }
  const tokenData = (await tokenRes.json()) as { access_token?: string };
  if (!tokenData.access_token) {
    return authErrorHtml(env, "Google did not return an access token. Please retry.", 400);
  }

  const userInfoRes = await fetch("https://openidconnect.googleapis.com/v1/userinfo", {
    headers: { Authorization: `Bearer ${tokenData.access_token}` },
  });
  if (!userInfoRes.ok) {
    return authErrorHtml(env, "Could not read your Google account profile. Please retry.", 400);
  }
  const info = (await userInfoRes.json()) as {
    email?: string;
    email_verified?: boolean;
    name?: string;
    picture?: string;
  };
  const email = (info.email ?? "").trim().toLowerCase();
  if (!info.email_verified || !isValidEmail(email)) {
    return authErrorHtml(env, "A verified Google email is required to sign in.", 400);
  }

  const safeGoogleAvatar = sanitizeGoogleAvatarUrl(info.picture);
  const emailHash = await hashWithPepper(`email:${email}`, getPepper(env));
  const existing = await env.DB.prepare("SELECT * FROM users WHERE email_hash = ?")
    .bind(emailHash)
    .first<UserRow>();

  if (existing) {
    if (existing.is_banned === 1) {
      return authErrorHtml(env, "This account has been suspended.", 403);
    }
    if (!existing.avatar_url && safeGoogleAvatar) {
      await env.DB.prepare("UPDATE users SET avatar_url = ? WHERE id = ?")
        .bind(safeGoogleAvatar, existing.id)
        .run();
    }
    const redirectUrl = await issueAuthCodeForFlow(env, flow, existing.id);
    if (!redirectUrl) {
      return authErrorHtml(env, "This sign-in session was already completed. Please retry from NamStage.", 409);
    }
    return redirectResponse(redirectUrl);
  }

  const freshCsrf = randomToken(24);
  const freshCsrfHash = await sha256Hex(freshCsrf);
  await env.DB.prepare(
    "UPDATE auth_flows SET oauth_state_hash = NULL, csrf_hash = ?, verified_email = ?, verified_name = ?, verified_avatar_url = ? WHERE id = ?",
  )
    .bind(
      freshCsrfHash,
      email,
      (info.name ?? email.split("@")[0] ?? "Player").slice(0, 48),
      safeGoogleAvatar,
      flow.id,
    )
    .run();

  return htmlResponse(
    renderAuthPage({
      flowId: flow.id,
      csrfToken: freshCsrf,
      turnstileSiteKey: "",
      googleEnabled: true,
      appOrigin: env.APP_ORIGIN,
      initialStep: "handle",
      suggestedHandle: suggestHandleFromEmailOrName(email, info.name),
    }),
    200,
    { "Cache-Control": "no-store" },
  );
}

const SetHandleSchema = z.object({
  flow_id: z.string().uuid(),
  csrf_token: z.string().min(10).max(200),
  handle: HandleSchema,
});

export async function handleFinishHandle(request: Request, env: AppEnv): Promise<Response> {
  const body = await readJsonBodyWithLimit(request, MAX_AUTH_BODY_BYTES);
  if (!body.ok) {
    return errorResponse(body.code, body.message, body.status);
  }
  const parsed = SetHandleSchema.safeParse(body.data);
  if (!parsed.success) {
    const first = parsed.error.issues[0];
    return errorResponse(
      "invalid_handle",
      first?.message ?? "Handle must be 3 to 24 lowercase letters, numbers, _, or -.",
      400,
    );
  }

  const flowCheck = await loadValidFlow(env, parsed.data.flow_id, parsed.data.csrf_token);
  if (!flowCheck.ok) return flowCheck.response;
  const { flow } = flowCheck;

  if (!flow.verified_email || flow.auth_code_hash) {
    return errorResponse("email_not_verified", "Verify your email or Google account first.", 400);
  }

  const email = flow.verified_email.trim().toLowerCase();
  const emailHash = await hashWithPepper(`email:${email}`, getPepper(env));
  const taken = await env.DB.prepare("SELECT id FROM users WHERE lower(handle) = ?")
    .bind(parsed.data.handle)
    .first<{ id: string }>();
  if (taken) {
    return errorResponse("handle_taken", `Handle @${parsed.data.handle} is already taken.`, 409);
  }

  const userId = crypto.randomUUID();
  const now = Math.floor(Date.now() / 1000);
  const displayName = (flow.verified_name || parsed.data.handle).slice(0, 48);
  const avatarUrl = (flow.verified_avatar_url || "").slice(0, 300);

  try {
    await env.DB.prepare(
      "INSERT INTO users (id, handle, display_name, email_hash, email, avatar_url, bio, website_url, is_verified, is_admin, is_banned, created_at) VALUES (?, ?, ?, ?, ?, ?, '', '', 0, 0, 0, ?)",
    )
      .bind(userId, parsed.data.handle, displayName, emailHash, email, avatarUrl, now)
      .run();
  } catch {
    return errorResponse("handle_taken", "That handle or email is already registered.", 409);
  }

  const redirectUrl = await issueAuthCodeForFlow(env, flow, userId);
  if (!redirectUrl) {
    return errorResponse("flow_used", "This sign-in session was already completed. Retry from NamStage.", 409);
  }
  return jsonResponse({ status: "complete", redirect_url: redirectUrl });
}

const TokenExchangeSchema = z.object({
  code: z.string().min(10).max(200),
  code_verifier: z.string().refine(validatePkceVerifier, "Invalid PKCE code_verifier."),
  redirect_uri: z.string().optional(),
});

export async function handleTokenExchange(request: Request, env: AppEnv): Promise<Response> {
  const body = await parseJsonOrForm(request);
  if (!body.ok) return body.response;
  const parsed = TokenExchangeSchema.safeParse(body.data);
  if (!parsed.success) {
    return errorResponse("invalid_grant", "code and valid code_verifier are required.", 400);
  }

  const now = Math.floor(Date.now() / 1000);
  const codeHash = await sha256Hex(parsed.data.code);
  const flow = await env.DB.prepare("SELECT * FROM auth_flows WHERE auth_code_hash = ?")
    .bind(codeHash)
    .first<AuthFlowRow>();

  if (
    !flow ||
    flow.used_at !== null ||
    !flow.user_id ||
    !flow.auth_code_expires_at ||
    flow.auth_code_expires_at <= now
  ) {
    return errorResponse("invalid_grant", "Authorization code is invalid or expired.", 400);
  }

  if (parsed.data.redirect_uri && parsed.data.redirect_uri !== flow.redirect_uri) {
    return errorResponse("invalid_grant", "redirect_uri mismatch.", 400);
  }

  const computedChallenge = await sha256Base64Url(parsed.data.code_verifier);
  const ok = await timingSafeEqualStrings(computedChallenge, flow.code_challenge);
  if (!ok) {
    return errorResponse("invalid_grant", "PKCE verification failed.", 400);
  }

  const consume = await env.DB.prepare(
    "UPDATE auth_flows SET used_at = ? WHERE id = ? AND used_at IS NULL",
  )
    .bind(now, flow.id)
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    return errorResponse("invalid_grant", "Authorization code has already been used.", 400);
  }

  const user = await env.DB.prepare("SELECT * FROM users WHERE id = ?")
    .bind(flow.user_id)
    .first<UserRow>();
  if (!user || user.is_banned === 1) {
    return errorResponse("account_unavailable", "Account not found or suspended.", 403);
  }

  const tokens = await createSessionTokens(env, user);
  return jsonResponse(tokens, 200, { "Cache-Control": "no-store" });
}

export async function handleRefreshToken(request: Request, env: AppEnv): Promise<Response> {
  const body = await parseJsonOrForm(request);
  if (!body.ok) return body.response;
  const refreshToken = typeof body.data.refresh_token === "string" ? body.data.refresh_token : "";
  if (!refreshToken || refreshToken.length < 20) {
    return errorResponse("invalid_grant", "refresh_token is required.", 400);
  }

  const now = Math.floor(Date.now() / 1000);
  const hash = await sha256Hex(refreshToken);
  const session = await env.DB.prepare(
    "SELECT id, user_id, expires_at, revoked_at FROM sessions WHERE refresh_token_hash = ?",
  )
    .bind(hash)
    .first<{ id: string; user_id: string; expires_at: number; revoked_at: number | null }>();

  if (!session || session.revoked_at !== null || session.expires_at <= now) {
    return errorResponse("invalid_grant", "Refresh token is invalid, expired, or revoked.", 401);
  }

  const revoke = await env.DB.prepare(
    "UPDATE sessions SET revoked_at = ? WHERE id = ? AND revoked_at IS NULL",
  )
    .bind(now, session.id)
    .run();
  if ((revoke.meta.changes ?? 0) !== 1) {
    return errorResponse("invalid_grant", "Refresh token has already been rotated.", 401);
  }

  const user = await env.DB.prepare("SELECT * FROM users WHERE id = ?")
    .bind(session.user_id)
    .first<UserRow>();
  if (!user || user.is_banned === 1) {
    return errorResponse("account_unavailable", "Account not found or suspended.", 403);
  }

  const tokens = await createSessionTokens(env, user);
  return jsonResponse(tokens, 200, { "Cache-Control": "no-store" });
}

export async function handleLogout(request: Request, env: AppEnv): Promise<Response> {
  const body = await parseJsonOrForm(request);
  if (!body.ok) return body.response;
  const refreshToken = typeof body.data.refresh_token === "string" ? body.data.refresh_token : "";
  if (refreshToken) {
    const now = Math.floor(Date.now() / 1000);
    const hash = await sha256Hex(refreshToken);
    await env.DB.prepare(
      "UPDATE sessions SET revoked_at = ? WHERE refresh_token_hash = ? AND revoked_at IS NULL",
    )
      .bind(now, hash)
      .run();
  }
  return jsonResponse({ ok: true });
}

export async function handleGetMe(request: Request, env: AppEnv): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;
  return jsonResponse({ user: toPrivateUser(authCheck.auth.row) });
}

const PatchMeSchema = z.object({
  display_name: DisplayNameSchema.optional(),
  bio: BioSchema.optional(),
  website_url: WebsiteUrlSchema.optional(),
  youtube_url: YoutubeUrlSchema.optional(),
  instagram_url: InstagramUrlSchema.optional(),
  handle: HandleSchema.optional(),
});

export async function handlePatchMe(request: Request, env: AppEnv): Promise<Response> {
  const authCheck = await requireAuth(request, env);
  if (!authCheck.ok) return authCheck.response;

  const body = await readJsonBodyWithLimit(request, MAX_AUTH_BODY_BYTES);
  if (!body.ok) return errorResponse(body.code, body.message, body.status);

  const parsed = PatchMeSchema.safeParse(body.data);
  if (!parsed.success) {
    const first = parsed.error.issues[0];
    return errorResponse("validation_error", first?.message ?? "Invalid profile update.", 400);
  }

  const current = authCheck.auth.row;
  const nextHandle = parsed.data.handle ?? current.handle;
  const nextDisplay = parsed.data.display_name ?? current.display_name;
  const nextBio = parsed.data.bio ?? current.bio;
  const nextWebsite = parsed.data.website_url ?? current.website_url;
  const nextYoutube = parsed.data.youtube_url ?? (current.youtube_url ?? "");
  const nextInstagram = parsed.data.instagram_url ?? (current.instagram_url ?? "");

  if (nextHandle.toLowerCase() !== current.handle.toLowerCase()) {
    const conflict = await env.DB.prepare("SELECT id FROM users WHERE lower(handle) = ? AND id != ?")
      .bind(nextHandle, current.id)
      .first<{ id: string }>();
    if (conflict) {
      return errorResponse("handle_taken", `Handle @${nextHandle} is already taken.`, 409);
    }
  }

  try {
    await env.DB.prepare(
      "UPDATE users SET handle = ?, display_name = ?, bio = ?, website_url = ?, youtube_url = ?, instagram_url = ? WHERE id = ?",
    )
      .bind(nextHandle, nextDisplay, nextBio, nextWebsite, nextYoutube, nextInstagram, current.id)
      .run();
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    if (/UNIQUE constraint failed/i.test(msg)) {
      return errorResponse("handle_taken", `Handle @${nextHandle} is already taken.`, 409);
    }
    throw err;
  }

  const updated = await env.DB.prepare("SELECT * FROM users WHERE id = ?")
    .bind(current.id)
    .first<UserRow>();
  if (!updated) {
    return errorResponse("not_found", "User not found.", 404);
  }
  return jsonResponse({ user: toPrivateUser(updated) });
}
