import type { AccessTokenPayload } from "./types";

const encoder = new TextEncoder();
const decoder = new TextDecoder();

export const JWT_ISSUER = "api.namstage.com";
export const ACCESS_TOKEN_TTL_SEC = 15 * 60; // 15 minutes
export const REFRESH_TOKEN_TTL_SEC = 90 * 24 * 60 * 60; // 90 days

export function bytesToHex(bytes: Uint8Array): string {
  let out = "";
  for (let i = 0; i < bytes.length; i++) {
    const b = bytes[i] ?? 0;
    out += b.toString(16).padStart(2, "0");
  }
  return out;
}

export function bytesToBase64Url(bytes: Uint8Array): string {
  let bin = "";
  for (let i = 0; i < bytes.length; i++) {
    bin += String.fromCharCode(bytes[i] ?? 0);
  }
  return btoa(bin).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/g, "");
}

export function base64UrlToBytes(input: string): Uint8Array {
  const padded = input.replace(/-/g, "+").replace(/_/g, "/");
  const padLen = (4 - (padded.length % 4)) % 4;
  const bin = atob(padded + "=".repeat(padLen));
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) {
    out[i] = bin.charCodeAt(i);
  }
  return out;
}

export function decodeBase64Strict(input: string): Uint8Array | null {
  const normalized = input.replace(/\s+/g, "");
  if (normalized.length === 0 || normalized.length % 4 === 1) {
    return null;
  }
  if (!/^[A-Za-z0-9+/]*={0,2}$/.test(normalized)) {
    return null;
  }
  try {
    const bin = atob(normalized);
    const out = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) {
      out[i] = bin.charCodeAt(i);
    }
    return out;
  } catch {
    return null;
  }
}

export async function sha256Hex(value: string): Promise<string> {
  const digest = await crypto.subtle.digest("SHA-256", encoder.encode(value));
  return bytesToHex(new Uint8Array(digest));
}

export async function sha256Base64Url(value: string): Promise<string> {
  const digest = await crypto.subtle.digest("SHA-256", encoder.encode(value));
  return bytesToBase64Url(new Uint8Array(digest));
}

export async function hashWithPepper(value: string, pepper: string): Promise<string> {
  return sha256Hex(`${pepper}:${value}`);
}

export function randomToken(numBytes = 32): string {
  const buf = new Uint8Array(numBytes);
  crypto.getRandomValues(buf);
  return bytesToBase64Url(buf);
}

/**
 * Generates an unbiased 6-digit numeric string (000000..999999) via rejection sampling.
 */
export function randomSixDigitCode(): string {
  const buf = new Uint32Array(1);
  const limit = Math.floor(0x100000000 / 1_000_000) * 1_000_000;
  let value = 0;
  do {
    crypto.getRandomValues(buf);
    value = buf[0] ?? 0;
  } while (value >= limit);
  return String(value % 1_000_000).padStart(6, "0");
}

export async function timingSafeEqualStrings(a: string, b: string): Promise<boolean> {
  const [hashA, hashB] = await Promise.all([
    crypto.subtle.digest("SHA-256", encoder.encode(a)),
    crypto.subtle.digest("SHA-256", encoder.encode(b)),
  ]);
  return crypto.subtle.timingSafeEqual(hashA, hashB);
}

async function importHmacKey(secret: string, usages: ("sign" | "verify")[]): Promise<CryptoKey> {
  return crypto.subtle.importKey(
    "raw",
    encoder.encode(secret),
    { name: "HMAC", hash: "SHA-256" },
    false,
    usages,
  );
}

export async function signAccessToken(
  user: { id: string; handle: string; is_admin: boolean },
  secret: string,
  nowSec = Math.floor(Date.now() / 1000),
): Promise<{ token: string; expires_in: number; expires_at: number }> {
  const header = bytesToBase64Url(encoder.encode(JSON.stringify({ alg: "HS256", typ: "JWT" })));
  const exp = nowSec + ACCESS_TOKEN_TTL_SEC;
  const payloadObj: AccessTokenPayload = {
    sub: user.id,
    handle: user.handle,
    is_admin: user.is_admin,
    iat: nowSec,
    exp,
    iss: JWT_ISSUER,
  };
  const payload = bytesToBase64Url(encoder.encode(JSON.stringify(payloadObj)));
  const signingInput = `${header}.${payload}`;
  const key = await importHmacKey(secret, ["sign"]);
  const sig = await crypto.subtle.sign("HMAC", key, encoder.encode(signingInput));
  const sigB64 = bytesToBase64Url(new Uint8Array(sig));
  return {
    token: `${signingInput}.${sigB64}`,
    expires_in: ACCESS_TOKEN_TTL_SEC,
    expires_at: exp,
  };
}

export async function verifyAccessToken(
  token: string,
  secret: string,
  nowSec = Math.floor(Date.now() / 1000),
): Promise<AccessTokenPayload | null> {
  const parts = token.split(".");
  if (parts.length !== 3) {
    return null;
  }
  const [headerB64, payloadB64, sigB64] = parts;
  if (!headerB64 || !payloadB64 || !sigB64) {
    return null;
  }
  let header: unknown;
  let payload: unknown;
  try {
    header = JSON.parse(decoder.decode(base64UrlToBytes(headerB64)));
    payload = JSON.parse(decoder.decode(base64UrlToBytes(payloadB64)));
  } catch {
    return null;
  }
  if (
    typeof header !== "object" ||
    header === null ||
    (header as { alg?: unknown }).alg !== "HS256" ||
    (header as { typ?: unknown }).typ !== "JWT"
  ) {
    return null;
  }
  const key = await importHmacKey(secret, ["verify"]);
  let sigBytes: Uint8Array;
  try {
    sigBytes = base64UrlToBytes(sigB64);
  } catch {
    return null;
  }
  const ok = await crypto.subtle.verify(
    "HMAC",
    key,
    sigBytes,
    encoder.encode(`${headerB64}.${payloadB64}`),
  );
  if (!ok) {
    return null;
  }
  if (typeof payload !== "object" || payload === null) {
    return null;
  }
  const p = payload as Partial<AccessTokenPayload>;
  if (
    typeof p.sub !== "string" ||
    typeof p.handle !== "string" ||
    typeof p.is_admin !== "boolean" ||
    typeof p.iat !== "number" ||
    typeof p.exp !== "number" ||
    p.iss !== JWT_ISSUER
  ) {
    return null;
  }
  if (p.exp <= nowSec || p.iat > nowSec + 60) {
    return null;
  }
  return p as AccessTokenPayload;
}
