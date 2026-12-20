import { hashWithPepper } from "./crypto";

export const CORS_HEADERS: Record<string, string> = {
  "Access-Control-Allow-Origin": "*",
  "Access-Control-Allow-Methods": "GET, POST, PUT, PATCH, DELETE, OPTIONS",
  "Access-Control-Allow-Headers": "Authorization, Content-Type",
  "Access-Control-Max-Age": "86400",
};

export const SECURITY_HEADERS: Record<string, string> = {
  "X-Content-Type-Options": "nosniff",
  "X-Frame-Options": "DENY",
  "Referrer-Policy": "strict-origin-when-cross-origin",
};

export const HTML_CSP_HEADER =
  "default-src 'self'; script-src 'self' 'unsafe-inline' https://challenges.cloudflare.com; style-src 'self' 'unsafe-inline' https://fonts.googleapis.com; font-src https://fonts.gstatic.com; img-src 'self' data: https:; frame-src https://challenges.cloudflare.com; connect-src 'self' https://challenges.cloudflare.com; base-uri 'self'; form-action 'self' http://127.0.0.1:*; frame-ancestors 'none'";

export function jsonResponse(data: unknown, status = 200, extraHeaders?: HeadersInit): Response {
  const headers = new Headers({
    "Content-Type": "application/json; charset=utf-8",
    ...SECURITY_HEADERS,
    ...CORS_HEADERS,
  });
  if (extraHeaders) {
    new Headers(extraHeaders).forEach((v, k) => headers.set(k, v));
  }
  return new Response(JSON.stringify(data), { status, headers });
}

export function errorResponse(
  code: string,
  message: string,
  status = 400,
  extra?: Record<string, unknown>,
): Response {
  return jsonResponse(
    {
      error: code,
      message,
      ...(extra ?? {}),
    },
    status,
  );
}

export function htmlResponse(body: string, status = 200, extraHeaders?: HeadersInit): Response {
  const headers = new Headers({
    "Content-Type": "text/html; charset=utf-8",
    "Content-Security-Policy": HTML_CSP_HEADER,
    ...SECURITY_HEADERS,
  });
  if (extraHeaders) {
    new Headers(extraHeaders).forEach((v, k) => headers.set(k, v));
  }
  return new Response(body, { status, headers });
}

export function redirectResponse(location: string, status: 302 | 303 = 302): Response {
  return new Response(null, {
    status,
    headers: {
      Location: location,
      ...SECURITY_HEADERS,
    },
  });
}

export function parseBearerToken(request: Request): string | null {
  const auth = request.headers.get("Authorization");
  if (!auth) {
    return null;
  }
  const match = auth.match(/^Bearer\s+(\S+)$/i);
  return match?.[1] ?? null;
}

export function parseCookies(request: Request): Record<string, string> {
  const header = request.headers.get("Cookie");
  if (!header) {
    return {};
  }
  const out: Record<string, string> = {};
  for (const part of header.split(";")) {
    const idx = part.indexOf("=");
    if (idx <= 0) continue;
    const key = part.slice(0, idx).trim();
    const val = part.slice(idx + 1).trim();
    try {
      out[key] = decodeURIComponent(val);
    } catch {
      out[key] = val;
    }
  }
  return out;
}

export function buildSetCookie(
  name: string,
  value: string,
  options: { maxAgeSec?: number; path?: string; httpOnly?: boolean; secure?: boolean; sameSite?: "Lax" | "Strict" } = {},
): string {
  const parts = [`${name}=${encodeURIComponent(value)}`];
  parts.push(`Path=${options.path ?? "/"}`);
  if (options.maxAgeSec !== undefined) {
    parts.push(`Max-Age=${options.maxAgeSec}`);
  }
  if (options.httpOnly !== false) {
    parts.push("HttpOnly");
  }
  if (options.secure !== false) {
    parts.push("Secure");
  }
  parts.push(`SameSite=${options.sameSite ?? "Lax"}`);
  return parts.join("; ");
}

export function getClientIp(request: Request): string {
  const cf = request.headers.get("CF-Connecting-IP");
  if (cf && cf.trim()) {
    return cf.trim();
  }
  const xff = request.headers.get("X-Forwarded-For");
  if (xff) {
    const first = xff.split(",")[0]?.trim();
    if (first) return first;
  }
  return "127.0.0.1";
}

export async function getClientIpHash(request: Request, pepper: string): Promise<string> {
  return hashWithPepper(`ip:${getClientIp(request)}`, pepper);
}

/**
 * Reads request body incrementally with a hard byte ceiling to avoid unbounded buffering.
 */
export async function readBytesWithLimit(
  request: Request,
  maxBytes: number,
): Promise<{ ok: true; bytes: Uint8Array } | { ok: false; error: "too_large" | "read_failed" }> {
  const declaredLen = request.headers.get("Content-Length");
  if (declaredLen !== null) {
    const parsed = Number.parseInt(declaredLen, 10);
    if (Number.isFinite(parsed) && parsed > maxBytes) {
      return { ok: false, error: "too_large" };
    }
  }
  if (!request.body) {
    return { ok: true, bytes: new Uint8Array(0) };
  }
  const reader = request.body.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  try {
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      total += value.byteLength;
      if (total > maxBytes) {
        await reader.cancel();
        return { ok: false, error: "too_large" };
      }
      chunks.push(value);
    }
  } catch {
    return { ok: false, error: "read_failed" };
  }
  const merged = new Uint8Array(total);
  let offset = 0;
  for (const chunk of chunks) {
    merged.set(chunk, offset);
    offset += chunk.byteLength;
  }
  return { ok: true, bytes: merged };
}

export async function readBodyTextWithLimit(
  request: Request,
  maxBytes: number,
): Promise<{ ok: true; text: string } | { ok: false; error: "too_large" | "read_failed" }> {
  const res = await readBytesWithLimit(request, maxBytes);
  if (!res.ok) return res;
  return { ok: true, text: new TextDecoder().decode(res.bytes) };
}

export async function readJsonBodyWithLimit(
  request: Request,
  maxBytes: number,
): Promise<
  | { ok: true; data: unknown }
  | { ok: false; status: number; code: string; message: string }
> {
  const read = await readBodyTextWithLimit(request, maxBytes);
  if (!read.ok) {
    if (read.error === "too_large") {
      return {
        ok: false,
        status: 413,
        code: "payload_too_large",
        message: `Request body exceeds ${maxBytes} bytes.`,
      };
    }
    return {
      ok: false,
      status: 400,
      code: "invalid_body",
      message: "Could not read request body.",
    };
  }
  if (!read.text.trim()) {
    return {
      ok: false,
      status: 400,
      code: "empty_body",
      message: "Request body is required.",
    };
  }
  try {
    return { ok: true, data: JSON.parse(read.text) };
  } catch {
    return {
      ok: false,
      status: 400,
      code: "invalid_json",
      message: "Request body must be valid JSON.",
    };
  }
}

export function isHttpsRequest(request: Request): boolean {
  const proto = new URL(request.url).protocol;
  return proto === "https:";
}

export function escapeHtml(raw: string): string {
  return raw
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

export function safeExternalUrl(raw: string): string | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  try {
    const u = new URL(trimmed);
    if (u.protocol === "https:" || u.protocol === "http:") {
      return u.toString();
    }
    return null;
  } catch {
    return null;
  }
}
