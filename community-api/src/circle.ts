import { z } from "zod";
import { canAccessPrivateCircle, requireAuth, sendEmailCode, toPrivateUser } from "./auth";
import { hashWithPepper, randomSixDigitCode, randomToken, sha256Hex, timingSafeEqualStrings } from "./crypto";
import {
  errorResponse,
  escapeHtml,
  getClientIpHash,
  htmlResponse,
  jsonResponse,
  readJsonBodyWithLimit,
} from "./http";
import { renderNotFoundPage } from "./pages";
import type { AppEnv, UserRow } from "./types";
import { HandleSchema, isValidEmail } from "./validators";

const INVITE_CODE_TTL_SEC = 10 * 60;
const INVITE_EMAIL_MAX_ATTEMPTS = 5;

interface CircleInviteRow {
  id: string;
  code_hash: string;
  created_by: string;
  note: string;
  max_uses: number;
  uses_count: number;
  expires_at: number;
  revoked_at: number | null;
  created_at: number;
}

function normalizeInviteCode(raw: string): string {
  const trimmed = raw.trim();
  const match = trimmed.match(/\/invite\/([A-Za-z0-9_-]{16,128})(?:[/?#]|$)/);
  if (match?.[1]) return match[1];
  return trimmed;
}

async function findActiveInviteByCode(env: AppEnv, rawCode: string): Promise<CircleInviteRow | null> {
  const code = normalizeInviteCode(rawCode);
  if (!/^[A-Za-z0-9_-]{16,128}$/.test(code)) return null;
  const codeHash = await sha256Hex(code);
  const now = Math.floor(Date.now() / 1000);
  const row = await env.DB.prepare(
    `SELECT * FROM circle_invites
     WHERE code_hash = ? AND revoked_at IS NULL AND expires_at > ? AND uses_count < max_uses
     LIMIT 1`,
  )
    .bind(codeHash, now)
    .first<CircleInviteRow>();
  return row ?? null;
}

async function consumeInviteAndGrantCircle(
  env: AppEnv,
  invite: CircleInviteRow,
  userId: string,
): Promise<boolean> {
  const now = Math.floor(Date.now() / 1000);
  const upd = await env.DB.prepare(
    `UPDATE circle_invites
     SET uses_count = uses_count + 1
     WHERE id = ? AND revoked_at IS NULL AND expires_at > ? AND uses_count < max_uses`,
  )
    .bind(invite.id, now)
    .run();
  if ((upd.meta.changes ?? 0) !== 1) {
    return false;
  }
  await env.DB.prepare("UPDATE users SET in_private_circle = 1 WHERE id = ?")
    .bind(userId)
    .run();
  return true;
}

const CreateInviteSchema = z.object({
  note: z.string().trim().max(80).optional().default(""),
  max_uses: z.number().int().min(1).max(20).optional().default(1),
  expires_days: z.number().int().min(1).max(30).optional().default(7),
});

export async function handleAdminListCircle(request: Request, env: AppEnv): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;
  if (auth.auth.row.is_admin !== 1) {
    return errorResponse("not_found", "Route not found.", 404);
  }

  const now = Math.floor(Date.now() / 1000);
  const [membersRes, invitesRes] = await Promise.all([
    env.DB.prepare(
      `SELECT id, handle, display_name, avatar_url, is_admin, in_private_circle, created_at
       FROM users
       WHERE (in_private_circle = 1 OR is_admin = 1) AND is_banned = 0
       ORDER BY is_admin DESC, created_at ASC`,
    ).all<{
      id: string;
      handle: string;
      display_name: string;
      avatar_url: string;
      is_admin: number;
      in_private_circle: number;
      created_at: number;
    }>(),
    env.DB.prepare(
      `SELECT id, note, max_uses, uses_count, expires_at, revoked_at, created_at
       FROM circle_invites
       WHERE revoked_at IS NULL AND expires_at > ? AND uses_count < max_uses
       ORDER BY created_at DESC
       LIMIT 50`,
    )
      .bind(now)
      .all<Omit<CircleInviteRow, "code_hash" | "created_by">>(),
  ]);

  return jsonResponse({
    members: (membersRes.results ?? []).map((m) => ({
      id: m.id,
      handle: m.handle,
      display_name: m.display_name,
      avatar_url: m.avatar_url,
      is_admin: m.is_admin === 1,
      created_at: m.created_at,
    })),
    invites: invitesRes.results ?? [],
  });
}

export async function handleAdminCreateInvite(request: Request, env: AppEnv): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;
  if (auth.auth.row.is_admin !== 1) {
    return errorResponse("not_found", "Route not found.", 404);
  }

  let bodyData: unknown = {};
  const ct = (request.headers.get("Content-Type") || "").toLowerCase();
  if (ct.includes("application/json")) {
    const read = await readJsonBodyWithLimit(request, 4096);
    if (!read.ok) return errorResponse(read.code, read.message, read.status);
    bodyData = read.data;
  }

  const parsed = CreateInviteSchema.safeParse(bodyData);
  if (!parsed.success) {
    return errorResponse("validation_error", parsed.error.issues[0]?.message ?? "Invalid invite payload.", 400);
  }

  const id = crypto.randomUUID();
  const code = randomToken(24);
  const codeHash = await sha256Hex(code);
  const now = Math.floor(Date.now() / 1000);
  const expiresAt = now + parsed.data.expires_days * 86400;

  await env.DB.prepare(
    `INSERT INTO circle_invites (id, code_hash, created_by, note, max_uses, uses_count, expires_at, revoked_at, created_at)
     VALUES (?, ?, ?, ?, ?, 0, ?, NULL, ?)`,
  )
    .bind(id, codeHash, auth.auth.row.id, parsed.data.note, parsed.data.max_uses, expiresAt, now)
    .run();

  return jsonResponse(
    {
      id,
      code,
      invite_url: `${env.APP_ORIGIN}/invite/${code}`,
      note: parsed.data.note,
      max_uses: parsed.data.max_uses,
      expires_at: expiresAt,
    },
    201,
    { "Cache-Control": "no-store" },
  );
}

export async function handleAdminRevokeInvite(
  request: Request,
  env: AppEnv,
  inviteId: string,
): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;
  if (auth.auth.row.is_admin !== 1) {
    return errorResponse("not_found", "Route not found.", 404);
  }

  const now = Math.floor(Date.now() / 1000);
  const res = await env.DB.prepare(
    "UPDATE circle_invites SET revoked_at = ? WHERE id = ? AND revoked_at IS NULL",
  )
    .bind(now, inviteId)
    .run();
  if ((res.meta.changes ?? 0) === 0) {
    return errorResponse("not_found", "Invite not found.", 404);
  }
  return jsonResponse({ ok: true, id: inviteId });
}

const SetMemberSchema = z.object({
  handle: HandleSchema,
  enabled: z.boolean(),
});

export async function handleAdminSetCircleMember(request: Request, env: AppEnv): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;
  if (auth.auth.row.is_admin !== 1) {
    return errorResponse("not_found", "Route not found.", 404);
  }

  const read = await readJsonBodyWithLimit(request, 4096);
  if (!read.ok) return errorResponse(read.code, read.message, read.status);
  const parsed = SetMemberSchema.safeParse(read.data);
  if (!parsed.success) {
    return errorResponse("validation_error", parsed.error.issues[0]?.message ?? "Invalid member payload.", 400);
  }

  const target = await env.DB.prepare(
    "SELECT id, handle, is_admin FROM users WHERE lower(handle) = ? AND is_banned = 0",
  )
    .bind(parsed.data.handle.toLowerCase())
    .first<{ id: string; handle: string; is_admin: number }>();
  if (!target) {
    return errorResponse("not_found", "User not found.", 404);
  }

  await env.DB.prepare("UPDATE users SET in_private_circle = ? WHERE id = ?")
    .bind(parsed.data.enabled ? 1 : 0, target.id)
    .run();

  return jsonResponse({
    ok: true,
    handle: target.handle,
    in_private_circle: parsed.data.enabled || target.is_admin === 1,
  });
}

const AcceptInviteSchema = z.object({
  code: z.string().trim().min(16).max(256),
});

export async function handleAcceptInviteAuthenticated(
  request: Request,
  env: AppEnv,
): Promise<Response> {
  const auth = await requireAuth(request, env);
  if (!auth.ok) return auth.response;

  const read = await readJsonBodyWithLimit(request, 4096);
  if (!read.ok) return errorResponse(read.code, read.message, read.status);
  const parsed = AcceptInviteSchema.safeParse(read.data);
  if (!parsed.success) {
    return errorResponse("not_found", "Invite not found.", 404);
  }

  if (canAccessPrivateCircle(auth.auth.row)) {
    return jsonResponse({ ok: true, already_member: true, user: toPrivateUser(auth.auth.row) });
  }

  const invite = await findActiveInviteByCode(env, parsed.data.code);
  if (!invite) {
    return errorResponse("not_found", "Invite not found or expired.", 404);
  }

  const ok = await consumeInviteAndGrantCircle(env, invite, auth.auth.row.id);
  if (!ok) {
    return errorResponse("not_found", "Invite not found or expired.", 404);
  }

  const updated = await env.DB.prepare("SELECT * FROM users WHERE id = ?")
    .bind(auth.auth.row.id)
    .first<UserRow>();

  return jsonResponse({
    ok: true,
    user: updated ? toPrivateUser(updated) : toPrivateUser({ ...auth.auth.row, in_private_circle: 1 }),
  });
}

function renderInvitePageHtml(code: string, appOrigin: string): string {
  const safeCode = escapeHtml(code);
  return `<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <meta name="robots" content="noindex, nofollow, noarchive" />
  <title>Private Invite · NamStage</title>
  <style>
    :root { color-scheme: dark; }
    * { box-sizing: border-box; margin: 0; padding: 0; }
    body {
      background: #131316; color: #F3F1EA;
      font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", "Inter", sans-serif;
      min-height: 100vh; display: flex; align-items: center; justify-content: center; padding: 24px;
    }
    .card {
      width: 100%; max-width: 420px; background: #22211F; border: 1px solid #363532;
      border-radius: 12px; padding: 28px;
    }
    h1 { font-size: 19px; font-weight: 600; margin-bottom: 8px; }
    p { font-size: 13.5px; color: #9C9A91; line-height: 1.5; margin-bottom: 18px; }
    label { display: block; font-size: 12px; color: #D6D3CA; margin-bottom: 6px; font-weight: 500; }
    input {
      width: 100%; height: 38px; padding: 0 12px; border-radius: 7px;
      border: 1px solid rgba(255,255,255,0.14); background: #181716; color: #F3F1EA;
      font-size: 14px; margin-bottom: 12px; outline: none;
    }
    input:focus { border-color: #7EA0FF; }
    button {
      width: 100%; height: 38px; border-radius: 7px; border: 1px solid rgba(60,107,229,0.55);
      background: rgba(60,107,229,0.24); color: #F3F1EA; font-size: 13.5px; font-weight: 600;
      cursor: pointer;
    }
    button:hover { background: rgba(60,107,229,0.34); }
    button:disabled { opacity: 0.5; cursor: default; }
    .msg { font-size: 13px; margin-top: 12px; line-height: 1.45; }
    .err { color: #FF7B80; }
    .ok { color: #3FB26B; }
    .hidden { display: none; }
    .code-in { font-family: ui-monospace, Menlo, monospace; letter-spacing: 0.25em; text-align: center; font-size: 18px; }
  </style>
</head>
<body>
  <div class="card">
    <h1>Private Vault Invite</h1>
    <p>Enter the email address of your NamStage account to accept this private invitation.</p>
    <form id="step-email">
      <label for="email">NamStage account email</label>
      <input id="email" type="email" autocomplete="email" placeholder="you@example.com" required />
      <button id="send-btn" type="submit">Send verification code</button>
    </form>
    <form id="step-code" class="hidden">
      <label for="code">6-digit code sent to your email</label>
      <input id="code" class="code-in" type="text" inputmode="numeric" maxlength="6" placeholder="000000" required />
      <button id="verify-btn" type="submit">Accept invite</button>
    </form>
    <div id="done" class="hidden">
      <p class="ok" style="margin-bottom:8px;font-weight:600;">You're in.</p>
      <p style="margin-bottom:0;">Open NamStage, go to Community, and click Refresh. The Private tab is now unlocked for your account.</p>
    </div>
    <div id="status" class="msg"></div>
  </div>
  <script>
    const inviteCode = ${JSON.stringify(safeCode)};
    const stepEmail = document.getElementById('step-email');
    const stepCode = document.getElementById('step-code');
    const doneEl = document.getElementById('done');
    const statusEl = document.getElementById('status');
    let savedEmail = '';

    stepEmail.addEventListener('submit', async (e) => {
      e.preventDefault();
      statusEl.className = 'msg';
      statusEl.textContent = '';
      const email = document.getElementById('email').value.trim();
      const btn = document.getElementById('send-btn');
      btn.disabled = true;
      try {
        const res = await fetch('/invite/' + encodeURIComponent(inviteCode) + '/send-code', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ email })
        });
        const data = await res.json();
        if (!res.ok) {
          statusEl.className = 'msg err';
          statusEl.textContent = data.message || 'Could not send code.';
          btn.disabled = false;
          return;
        }
        savedEmail = email;
        stepEmail.classList.add('hidden');
        stepCode.classList.remove('hidden');
        document.getElementById('code').focus();
      } catch {
        statusEl.className = 'msg err';
        statusEl.textContent = 'Network error. Please try again.';
        btn.disabled = false;
      }
    });

    stepCode.addEventListener('submit', async (e) => {
      e.preventDefault();
      statusEl.className = 'msg';
      statusEl.textContent = '';
      const code = document.getElementById('code').value.trim();
      const btn = document.getElementById('verify-btn');
      btn.disabled = true;
      try {
        const res = await fetch('/invite/' + encodeURIComponent(inviteCode) + '/verify', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ email: savedEmail, code })
        });
        const data = await res.json();
        if (!res.ok) {
          statusEl.className = 'msg err';
          statusEl.textContent = data.message || 'Invalid code.';
          btn.disabled = false;
          return;
        }
        stepCode.classList.add('hidden');
        doneEl.classList.remove('hidden');
      } catch {
        statusEl.className = 'msg err';
        statusEl.textContent = 'Network error. Please try again.';
        btn.disabled = false;
      }
    });
  </script>
</body>
</html>`;
}

export async function handleGetInvitePage(
  env: AppEnv,
  rawCode: string,
): Promise<Response> {
  const invite = await findActiveInviteByCode(env, rawCode);
  if (!invite) {
    return htmlResponse(renderNotFoundPage("Page not found.", env.APP_ORIGIN), 404);
  }
  return htmlResponse(renderInvitePageHtml(normalizeInviteCode(rawCode), env.APP_ORIGIN), 200, {
    "Cache-Control": "no-store",
    "X-Robots-Tag": "noindex, nofollow, noarchive",
  });
}

export async function handleInviteSendCode(
  request: Request,
  env: AppEnv,
  rawCode: string,
): Promise<Response> {
  const invite = await findActiveInviteByCode(env, rawCode);
  if (!invite) {
    return errorResponse("not_found", "Invite not found or expired.", 404);
  }
  const read = await readJsonBodyWithLimit(request, 4096);
  if (!read.ok) return errorResponse(read.code, read.message, read.status);

  const email =
    typeof (read.data as { email?: unknown })?.email === "string"
      ? (read.data as { email: string }).email.trim().toLowerCase()
      : "";
  if (!isValidEmail(email)) {
    return errorResponse("validation_error", "Please enter a valid email address.", 400);
  }

  const emailHash = await hashWithPepper(`email:${email}`, env.EMAIL_HASH_PEPPER ?? "");
  const user = await env.DB.prepare(
    "SELECT id, email, is_banned FROM users WHERE email_hash = ? OR lower(email) = ? LIMIT 1",
  )
    .bind(emailHash, email)
    .first<{ id: string; email: string; is_banned: number }>();

  if (!user || user.is_banned === 1) {
    return errorResponse(
      "account_required",
      "Sign in to NamStage with this email first so your account exists, then accept the invite.",
      400,
    );
  }

  const now = Math.floor(Date.now() / 1000);
  const ipHash = await getClientIpHash(request, env.EMAIL_HASH_PEPPER ?? "");
  const recent = await env.DB.prepare(
    "SELECT COUNT(*) AS cnt FROM email_codes WHERE email = ? AND created_at >= ?",
  )
    .bind(email, now - 3600)
    .first<{ cnt: number }>();
  if ((recent?.cnt ?? 0) >= 5) {
    return errorResponse("rate_limited", "Too many code requests. Try again later.", 429);
  }

  const sixDigit = randomSixDigitCode();
  const sixHash = await sha256Hex(sixDigit);
  await env.DB.prepare(
    `INSERT INTO email_codes (id, email, code_hash, pkce_challenge, redirect_uri, attempts, ip_hash, created_at, expires_at, used_at)
     VALUES (?, ?, ?, ?, ?, 0, ?, ?, ?, NULL)`,
  )
    .bind(
      crypto.randomUUID(),
      email,
      sixHash,
      invite.code_hash,
      `invite:${invite.id}`,
      ipHash,
      now,
      now + INVITE_CODE_TTL_SEC,
    )
    .run();

  const sent = await sendEmailCode(env, email, sixDigit);
  if (!sent.ok) {
    return errorResponse("email_error", sent.message, 500);
  }
  return jsonResponse({
    ok: true,
    ...(sent.devCode ? { dev_code: sent.devCode } : {}),
  });
}

export async function handleInviteVerifyCode(
  request: Request,
  env: AppEnv,
  rawCode: string,
): Promise<Response> {
  const invite = await findActiveInviteByCode(env, rawCode);
  if (!invite) {
    return errorResponse("not_found", "Invite not found or expired.", 404);
  }

  const read = await readJsonBodyWithLimit(request, 4096);
  if (!read.ok) return errorResponse(read.code, read.message, read.status);

  const email =
    typeof (read.data as { email?: unknown })?.email === "string"
      ? (read.data as { email: string }).email.trim().toLowerCase()
      : "";
  const sixDigit =
    typeof (read.data as { code?: unknown })?.code === "string"
      ? (read.data as { code: string }).code.trim()
      : "";
  if (!isValidEmail(email) || !/^\d{6}$/.test(sixDigit)) {
    return errorResponse("validation_error", "Enter the 6-digit code sent to your email.", 400);
  }

  const now = Math.floor(Date.now() / 1000);
  const row = await env.DB.prepare(
    `SELECT id, code_hash, attempts, expires_at
     FROM email_codes
     WHERE email = ? AND redirect_uri = ? AND used_at IS NULL
     ORDER BY created_at DESC
     LIMIT 1`,
  )
    .bind(email, `invite:${invite.id}`)
    .first<{ id: string; code_hash: string; attempts: number; expires_at: number }>();

  if (!row || row.expires_at <= now || row.attempts >= INVITE_EMAIL_MAX_ATTEMPTS) {
    return errorResponse("invalid_code", "Verification code is invalid or expired.", 400);
  }

  const providedHash = await sha256Hex(sixDigit);
  if (!(await timingSafeEqualStrings(providedHash, row.code_hash))) {
    await env.DB.prepare("UPDATE email_codes SET attempts = attempts + 1 WHERE id = ?")
      .bind(row.id)
      .run();
    return errorResponse("invalid_code", "Incorrect verification code.", 400);
  }

  await env.DB.prepare("UPDATE email_codes SET used_at = ? WHERE id = ?")
    .bind(now, row.id)
    .run();

  const emailHash = await hashWithPepper(`email:${email}`, env.EMAIL_HASH_PEPPER ?? "");
  const user = await env.DB.prepare(
    "SELECT id, is_banned FROM users WHERE email_hash = ? OR lower(email) = ? LIMIT 1",
  )
    .bind(emailHash, email)
    .first<{ id: string; is_banned: number }>();
  if (!user || user.is_banned === 1) {
    return errorResponse("not_found", "Account not found.", 404);
  }

  const granted = await consumeInviteAndGrantCircle(env, invite, user.id);
  if (!granted) {
    return errorResponse("not_found", "Invite has already been used or expired.", 404);
  }
  return jsonResponse({ ok: true });
}
