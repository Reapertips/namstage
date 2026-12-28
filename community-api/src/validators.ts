import { z } from "zod";
import type {
  ChainSummaryItem,
  ExternalPluginRef,
  RigCategory,
  RigSort,
  Tone3000Ref,
} from "./types";

export const MAX_PRESET_JSON_BYTES = 128 * 1024; // 128 KB
export const MAX_BOARD_PNG_BYTES = 512 * 1024; // 512 KB
export const BOARD_PNG_WIDTH = 640;
export const BOARD_PNG_HEIGHT = 360;
export const MAX_EXTFX_STATE_B64_CHARS = 64 * 1024; // 64 KB cap per slot
export const MAX_JSON_REQUEST_BYTES = 960 * 1024; // enough for 128 KB preset + base64 512 KB PNG (~683 KB) + metadata
export const MAX_MULTIPART_REQUEST_BYTES = 960 * 1024;
export const MAX_RIG_BUNDLE_BYTES = 25 * 1024 * 1024; // 25 MB max .namrig bundle for private circle rigs
export const MAX_PRIVATE_MULTIPART_REQUEST_BYTES = 26 * 1024 * 1024;

export const RIG_CATEGORIES: readonly RigCategory[] = [
  "dist",
  "crunch",
  "lead",
  "clean",
  "special",
];

export const RIG_SORTS: readonly RigSort[] = ["featured", "popular", "latest", "saved"];

export const MODULE_LABELS: Readonly<Record<string, string>> = {
  comp: "Comp",
  swell: "Swell",
  drive: "Drive",
  fuzz: "Fuzz",
  amp: "Amp",
  cab: "Cab",
  phaser: "Phaser",
  chorus: "Chorus",
  flanger: "Flanger",
  tremolo: "Tremolo",
  octaver: "Octaver",
  wah: "Auto-Wah",
  delay: "Delay",
  reverb: "Reverb",
  eq: "6-Band EQ",
  utility: "Utility",
  nam_pedal: "NAM Pedal",
  ext_fx: "VST3 / AU",
  widener: "Widener",
  tape: "Lo-Fi Tape",
  synth: "Guitar Synth",
  bass_driver: "Bass Driver",
  multiband_drive: "Multiband Drive",
};

const KNOWN_TOP_LEVEL_KEYS = new Set([
  "version",
  "schema_version",
  "active_preset_id",
  "active_preset_name",
  "active_preset_folder",
  "active_preset_tag",
  "preset_dirty",
  "amp_model_id",
  "cab_a_ir_id",
  "cab_b_ir_id",
  "amp_b_model_id",
  "cab_b_a_ir_id",
  "cab_b_b_ir_id",
  "drive_preset_id",
  "cab_preset_id",
  "delay_preset_id",
  "reverb_preset_id",
  "params",
  "chain",
  "chain_b",
  "chain_b_initialized",
  "dual_enabled",
  "dual_split_mode",
  "comp_nam_path",
  "drive_nam_path",
  "nam_model_path",
  "cab_a_ir_path",
  "cab_b_ir_path",
  "reverb_ir_path",
  "comp_b_nam_path",
  "drive_b_nam_path",
  "nam_b_model_path",
  "cab_b_a_ir_path",
  "cab_b_b_ir_path",
  "reverb_b_ir_path",
  "lock_input",
  "lock_gate",
  "lock_output",
  "lock_transpose",
  "lock_doubler",
  "active_scene",
  "scenes",
  "ab_active",
  "preset_meta",
  "master_bpm",
  "tempo_follow_host",
  "time_sig_num",
  "time_sig_den",
  "metronome_rhythm",
  "metronome_beat_states",
  "output_mono_check",
  "output_dim_12db",
]);

export const RESERVED_HANDLES = new Set([
  "admin",
  "administrator",
  "api",
  "auth",
  "community",
  "dmca",
  "download",
  "downloads",
  "help",
  "legal",
  "login",
  "logout",
  "me",
  "namstage",
  "official",
  "privacy",
  "reapertips",
  "rig",
  "rigs",
  "root",
  "security",
  "settings",
  "signin",
  "signup",
  "support",
  "system",
  "terms",
  "tone3000",
  "user",
  "users",
  "www",
]);

export const HandleSchema = z
  .string()
  .trim()
  .toLowerCase()
  .min(3, "Handle must be 3 to 24 characters.")
  .max(24, "Handle must be 3 to 24 characters.")
  .regex(/^[a-z0-9][a-z0-9_-]{1,22}[a-z0-9]$/, "Use lowercase letters, numbers, underscores, or hyphens.")
  .refine((v) => !RESERVED_HANDLES.has(v), "That handle is reserved.");

export const DisplayNameSchema = z
  .string()
  .trim()
  .min(1, "Display name is required.")
  .max(48, "Display name must be 48 characters or fewer.");

export const BioSchema = z
  .string()
  .trim()
  .max(160, "Bio must be 160 characters or fewer.");

export const WebsiteUrlSchema = z
  .string()
  .trim()
  .max(200, "Website URL is too long.")
  .refine((val) => {
    if (!val) return true;
    try {
      const u = new URL(val);
      return (u.protocol === "https:" || u.protocol === "http:") && !u.username && !u.password;
    } catch {
      return false;
    }
  }, "Website URL must start with http:// or https://.");

function makeAllowedHostUrlSchema(label: string, hosts: readonly string[]) {
  return z
    .string()
    .trim()
    .max(200, `${label} URL is too long.`)
    .refine((val) => {
      if (!val) return true;
      try {
        const u = new URL(val);
        return (
          u.protocol === "https:" &&
          !u.username &&
          !u.password &&
          hosts.includes(u.hostname.toLowerCase())
        );
      } catch {
        return false;
      }
    }, `${label} URL must be a valid https:// link on ${hosts[0]}.`);
}

export const YoutubeUrlSchema = makeAllowedHostUrlSchema("YouTube", [
  "youtube.com",
  "www.youtube.com",
  "m.youtube.com",
  "youtu.be",
]);

export const InstagramUrlSchema = makeAllowedHostUrlSchema("Instagram", [
  "instagram.com",
  "www.instagram.com",
]);

export const Tone3000RefSchema = z.object({
  tone_id: z.string().trim().min(1).max(80).regex(/^[A-Za-z0-9._-]+$/),
  variant_id: z.string().trim().max(80).regex(/^[A-Za-z0-9._-]*$/).default(""),
  title: z.string().trim().min(1).max(120),
  creator: z.string().trim().max(80).default(""),
  gear: z.string().trim().max(120).default(""),
  format: z.string().trim().max(40).default("nam"),
});

export const ExternalPluginRefSchema = z.object({
  format: z.enum(["vst3", "au"]),
  name: z.string().trim().min(1).max(100),
  vendor: z.string().trim().max(100).default(""),
  uid: z.string().trim().min(1).max(120),
});

export const RigCategorySchema = z.enum(["dist", "crunch", "lead", "clean", "special"]);

export const RigSubmissionSchema = z.object({
  title: z.string().trim().min(3, "Title must be 3 to 60 characters.").max(60, "Title must be 3 to 60 characters."),
  category: RigCategorySchema,
  note: z.string().trim().max(500, "Note must be 500 characters or fewer.").default(""),
  gear_meta: z.string().trim().max(80, "Gear tag must be 80 characters or fewer.").default(""),
  tags: z
    .array(
      z
        .string()
        .trim()
        .min(1)
        .max(24)
        .regex(/^[A-Za-z0-9 -]{1,24}$/, "Tags may only contain letters, numbers, spaces, and hyphens."),
    )
    .max(3, "Up to 3 tags allowed.")
    .default([]),
  namstage_min_version: z
    .string()
    .trim()
    .regex(/^\d+\.\d+\.\d+$/, "Version must look like 2.0.0.")
    .default("2.0.0"),
  preset_json: z.union([z.record(z.string(), z.unknown()), z.string()]),
  tone3000_refs: z.array(Tone3000RefSchema).max(24).default([]),
  external_plugins: z.array(ExternalPluginRefSchema).max(32).default([]),
  board_image_png_b64: z.string().optional(),
});

export function validateLoopbackRedirectUri(raw: string): string | null {
  try {
    const u = new URL(raw);
    if (u.protocol !== "http:") return null;
    if (u.hostname !== "127.0.0.1") return null;
    if (!u.port) return null;
    const port = Number.parseInt(u.port, 10);
    if (!Number.isInteger(port) || port < 1024 || port > 65535) return null;
    if (u.pathname !== "/callback") return null;
    if (u.username || u.password || u.search || u.hash) return null;
    return `http://127.0.0.1:${port}/callback`;
  } catch {
    return null;
  }
}

export function validatePkceChallenge(raw: string): boolean {
  return /^[A-Za-z0-9_-]{43,128}$/.test(raw);
}

export function validatePkceVerifier(raw: string): boolean {
  return /^[A-Za-z0-9._~-]{43,128}$/.test(raw);
}

export function isValidUuid(value: string): boolean {
  return /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(value);
}

export function isValidEmail(email: string): boolean {
  if (email.length < 5 || email.length > 254) return false;
  return /^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(email);
}

export function slugifyTitle(title: string): string {
  const base = title
    .toLowerCase()
    .normalize("NFKD")
    .replace(/[\u0300-\u036f]/g, "")
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-+|-+$/g, "")
    .slice(0, 48);
  return base || "rig";
}

export function parseQueryInt(raw: string | null, fallback: number, min: number, max: number): number {
  if (raw === null || raw.trim() === "") return fallback;
  const parsed = Number.parseInt(raw, 10);
  if (!Number.isFinite(parsed)) return fallback;
  return Math.max(min, Math.min(max, parsed));
}

function basenameFromPath(pathLike: string): string {
  const parts = pathLike.split(/[\\/]/);
  const last = parts[parts.length - 1]?.trim();
  return last || pathLike.slice(0, 64);
}

function safetyErrorMessage(filename: string): string {
  return `For safety and copyright, Community rigs only allow NamStage factory assets and TONE3000 captures. Replace or remove ${filename} to publish.`;
}

function isSafeFactoryRef(value: string): boolean {
  if (!value.startsWith("factory://")) return false;
  const rest = value.slice("factory://".length);
  if (!rest || rest.length > 160) return false;
  if (rest.includes("..") || rest.includes("\\") || /[\u0000-\u001f]/.test(rest)) return false;
  return /^[A-Za-z0-9._:/-]+$/.test(rest);
}

function parseTone3000Uri(value: string): { tone_id: string; variant_id: string } | null {
  if (!value.startsWith("t3k://")) return null;
  const rest = value.slice("t3k://".length);
  if (!rest || rest.includes("..") || rest.includes("\\") || /[\u0000-\u001f]/.test(rest)) return null;
  const parts = rest.split("/");
  if (parts.length === 1 && parts[0] && /^[A-Za-z0-9._-]+$/.test(parts[0])) {
    return { tone_id: parts[0], variant_id: "" };
  }
  if (
    parts.length === 2 &&
    parts[0] &&
    parts[1] !== undefined &&
    /^[A-Za-z0-9._-]+$/.test(parts[0]) &&
    /^[A-Za-z0-9._-]*$/.test(parts[1])
  ) {
    return { tone_id: parts[0], variant_id: parts[1] };
  }
  return null;
}

const SNEAKY_LOCAL_MEDIA_PATH_RE =
  /(?:^(?:\/|~\/|file:\/\/|\\\\|[A-Za-z]:\\)|\.(?:nam|wav|flac|aiff?|vst3|component|dll|so)$)/i;

const DISPLAY_TEXT_KEYS = new Set([
  "active_preset_name",
  "active_preset_folder",
  "custom_label",
  "name",
  "vendor",
]);

function looksLikeUnsafeLocalFile(value: string, fieldKey = ""): boolean {
  const trimmed = value.trim();
  if (!trimmed) return false;
  if (trimmed.startsWith("factory://") || trimmed.startsWith("t3k://")) return false;
  if (
    /(?:^(?:\/|~\/|file:\/\/|\\\\|[A-Za-z]:[\\/]))/.test(trimmed) &&
    /\.(?:nam|wav|flac|aiff?|vst3|component|dll|so)(?:$|[?#])/i.test(trimmed)
  ) {
    return true;
  }
  // Display text fields (e.g. preset name "5150.nam") should still reject actual filesystem paths above,
  // but should not fail merely for ending in a media extension.
  if (DISPLAY_TEXT_KEYS.has(fieldKey)) {
    return false;
  }
  if (
    SNEAKY_LOCAL_MEDIA_PATH_RE.test(trimmed) &&
    /\.(?:nam|wav|flac|aiff?|vst3|component|dll|so)$/i.test(trimmed)
  ) {
    return true;
  }
  return false;
}

function isPathFieldKey(key: string): boolean {
  const lower = key.toLowerCase();
  return lower === "path" || lower === "custom_path" || lower === "bundle_path" || lower.endsWith("_path");
}

function isToneRefMapped(
  parsed: { tone_id: string; variant_id: string },
  refs: readonly Tone3000Ref[],
): boolean {
  return refs.some((r) => {
    if (r.tone_id !== parsed.tone_id) return false;
    if (!parsed.variant_id) return true;
    if (!r.variant_id) return false;
    return r.variant_id === parsed.variant_id;
  });
}

function validatePresetObjectTree(
  node: unknown,
  pathStr: string,
  toneRefs: readonly Tone3000Ref[],
  derivedExtFx: ExternalPluginRef[],
  depth = 0,
  fieldKey = "",
  allowPrivateAssets = false,
): { ok: true } | { ok: false; code: string; message: string; blockedFile?: string } {
  if (depth > 16) {
    return {
      ok: false,
      code: "invalid_preset_schema",
      message: "Preset JSON nesting depth exceeds maximum allowed level.",
    };
  }
  if (node === null || typeof node === "boolean") {
    return { ok: true };
  }
  if (typeof node === "number") {
    if (!Number.isFinite(node)) {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: `Non-finite number at ${pathStr}.`,
      };
    }
    return { ok: true };
  }
  if (typeof node === "string") {
    if (node.includes("\u0000")) {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: `Invalid control character at ${pathStr}.`,
      };
    }
    if (!allowPrivateAssets && looksLikeUnsafeLocalFile(node, fieldKey)) {
      const filename = basenameFromPath(node);
      return {
        ok: false,
        code: "blocked_custom_asset",
        message: safetyErrorMessage(filename),
        blockedFile: filename,
      };
    }
    return { ok: true };
  }
  if (Array.isArray(node)) {
    if (node.length > 256) {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: `Array at ${pathStr} exceeds maximum length.`,
      };
    }
    for (let i = 0; i < node.length; i++) {
      const res = validatePresetObjectTree(node[i], `${pathStr}[${i}]`, toneRefs, derivedExtFx, depth + 1, "", allowPrivateAssets);
      if (!res.ok) return res;
    }
    return { ok: true };
  }
  if (typeof node !== "object") {
    return {
      ok: false,
      code: "invalid_preset_schema",
      message: `Unsupported value at ${pathStr}.`,
    };
  }

  const obj = node as Record<string, unknown>;
  for (const [key, val] of Object.entries(obj)) {
    if (key === "__proto__" || key === "constructor" || key === "prototype") {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: `Disallowed key "${key}" in preset JSON.`,
      };
    }
    const fieldPath = pathStr ? `${pathStr}.${key}` : key;

    // Validate external FX block specifically
    if (key === "ext_fx" && val !== null && val !== undefined) {
      if (typeof val !== "object" || Array.isArray(val)) {
        return {
          ok: false,
          code: "invalid_preset_schema",
          message: `Invalid ext_fx object at ${fieldPath}.`,
        };
      }
      const ef = val as Record<string, unknown>;
      for (const pKey of ["path", "bundle_path"]) {
        const pv = ef[pKey];
        if (pv !== undefined && pv !== null && pv !== "") {
          const fname = typeof pv === "string" ? basenameFromPath(pv) : pKey;
          return {
            ok: false,
            code: "blocked_custom_asset",
            message: `Machine-local plugin paths must be stripped before publishing (${fname}).`,
            blockedFile: fname,
          };
        }
      }
      if (ef.state_b64 !== undefined) {
        if (typeof ef.state_b64 !== "string" || ef.state_b64.length > MAX_EXTFX_STATE_B64_CHARS) {
          return {
            ok: false,
            code: "invalid_preset_schema",
            message: `ext_fx.state_b64 at ${fieldPath} exceeds the 64 KB slot limit.`,
          };
        }
      }
      const fmt = ef.format;
      if (fmt === "vst3" || fmt === "au") {
        const name = typeof ef.name === "string" ? ef.name.trim().slice(0, 100) : "";
        const vendor = typeof ef.vendor === "string" ? ef.vendor.trim().slice(0, 100) : "";
        const uid = typeof ef.uid === "string" ? ef.uid.trim().slice(0, 120) : "";
        if (name && uid) {
          derivedExtFx.push({ format: fmt, name, vendor, uid });
        }
      } else if (fmt !== undefined && fmt !== "") {
        return {
          ok: false,
          code: "invalid_preset_schema",
          message: `Unsupported external plugin format at ${fieldPath}.format.`,
        };
      }
      // Continue recursing for nested keys (quick_knobs, etc.)
      const nested = validatePresetObjectTree(ef, fieldPath, toneRefs, derivedExtFx, depth + 1, "", allowPrivateAssets);
      if (!nested.ok) return nested;
      continue;
    }

    // Strict check on any path field anywhere in preset_json
    if (isPathFieldKey(key)) {
      if (val === undefined || val === null || val === "") {
        continue;
      }
      if (typeof val !== "string") {
        return {
          ok: false,
          code: "invalid_preset_schema",
          message: `Path field ${fieldPath} must be a string.`,
        };
      }
      if (allowPrivateAssets) {
        continue;
      }
      const trimmed = val.trim();
      if (!trimmed) continue;

      if (trimmed.startsWith("factory://")) {
        if (!isSafeFactoryRef(trimmed)) {
          const fname = basenameFromPath(trimmed);
          return {
            ok: false,
            code: "blocked_custom_asset",
            message: safetyErrorMessage(fname),
            blockedFile: fname,
          };
        }
        continue;
      }

      if (trimmed.startsWith("t3k://")) {
        const parsed = parseTone3000Uri(trimmed);
        if (!parsed) {
          const fname = basenameFromPath(trimmed);
          return {
            ok: false,
            code: "blocked_custom_asset",
            message: safetyErrorMessage(fname),
            blockedFile: fname,
          };
        }
        if (!isToneRefMapped(parsed, toneRefs)) {
          return {
            ok: false,
            code: "unmapped_tone3000_ref",
            message: `Asset reference ${trimmed} does not match any entry in tone3000_refs.`,
            blockedFile: trimmed,
          };
        }
        continue;
      }

      // Any non-empty local/external path that isn't factory:// or mapped t3k:// is strictly rejected!
      const filename = basenameFromPath(trimmed);
      return {
        ok: false,
        code: "blocked_custom_asset",
        message: safetyErrorMessage(filename),
        blockedFile: filename,
      };
    }

    const res = validatePresetObjectTree(val, fieldPath, toneRefs, derivedExtFx, depth + 1, key, allowPrivateAssets);
    if (!res.ok) return res;
  }
  return { ok: true };
}

export interface ValidatedRigSubmission {
  title: string;
  category: RigCategory;
  note: string;
  gear_meta: string;
  tags: string[];
  namstage_min_version: string;
  preset_obj: Record<string, unknown>;
  preset_json_str: string;
  chain_summary: ChainSummaryItem[];
  tone3000_refs: Tone3000Ref[];
  external_plugins: ExternalPluginRef[];
  has_external_plugins: boolean;
}

export function validateRigSubmission(
  raw: unknown,
  opts: { allowPrivateAssets?: boolean } = {},
): { ok: true; value: ValidatedRigSubmission; board_image_png_b64?: string } | {
  ok: false;
  code: string;
  message: string;
  blockedFile?: string;
} {
  const parsed = RigSubmissionSchema.safeParse(raw);
  if (!parsed.success) {
    const first = parsed.error.issues[0];
    return {
      ok: false,
      code: "validation_error",
      message: first ? `${first.path.join(".") || "body"}: ${first.message}` : "Invalid rig payload.",
    };
  }

  const data = parsed.data;
  let presetObj: Record<string, unknown>;
  let presetJsonStr: string;

  if (typeof data.preset_json === "string") {
    const byteLen = new TextEncoder().encode(data.preset_json).byteLength;
    if (byteLen > MAX_PRESET_JSON_BYTES) {
      return {
        ok: false,
        code: "preset_too_large",
        message: `preset_json exceeds the ${MAX_PRESET_JSON_BYTES} byte limit.`,
      };
    }
    try {
      const parsedPreset = JSON.parse(data.preset_json);
      if (typeof parsedPreset !== "object" || parsedPreset === null || Array.isArray(parsedPreset)) {
        return {
          ok: false,
          code: "invalid_preset_schema",
          message: "preset_json must be a JSON object.",
        };
      }
      presetObj = parsedPreset as Record<string, unknown>;
    } catch {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: "preset_json must be valid JSON.",
      };
    }
    presetJsonStr = JSON.stringify(presetObj);
  } else {
    presetObj = data.preset_json;
    presetJsonStr = JSON.stringify(presetObj);
  }

  const canonicalBytes = new TextEncoder().encode(presetJsonStr).byteLength;
  if (canonicalBytes > MAX_PRESET_JSON_BYTES) {
    return {
      ok: false,
      code: "preset_too_large",
      message: `preset_json exceeds the ${MAX_PRESET_JSON_BYTES} byte limit.`,
    };
  }

  // Enforce known top-level keys on preset_json
  for (const key of Object.keys(presetObj)) {
    if (!KNOWN_TOP_LEVEL_KEYS.has(key)) {
      return {
        ok: false,
        code: "invalid_preset_schema",
        message: `Unknown top-level field "${key}" in preset_json.`,
      };
    }
  }

  // Basic type checks on key NamStage top-level fields
  if (presetObj.params !== undefined && (typeof presetObj.params !== "object" || presetObj.params === null || Array.isArray(presetObj.params))) {
    return { ok: false, code: "invalid_preset_schema", message: "preset_json.params must be an object." };
  }
  if (presetObj.chain !== undefined && !Array.isArray(presetObj.chain)) {
    return { ok: false, code: "invalid_preset_schema", message: "preset_json.chain must be an array." };
  }
  if (presetObj.chain_b !== undefined && !Array.isArray(presetObj.chain_b)) {
    return { ok: false, code: "invalid_preset_schema", message: "preset_json.chain_b must be an array." };
  }
  if (presetObj.scenes !== undefined && !Array.isArray(presetObj.scenes)) {
    return { ok: false, code: "invalid_preset_schema", message: "preset_json.scenes must be an array." };
  }

  const derivedExtFx: ExternalPluginRef[] = [];
  const treeCheck = validatePresetObjectTree(
    presetObj,
    "preset_json",
    data.tone3000_refs,
    derivedExtFx,
    0,
    "",
    Boolean(opts.allowPrivateAssets),
  );
  if (!treeCheck.ok) {
    return treeCheck;
  }

  // Merge declared external_plugins with any ext_fx slots embedded in chain (dedup by format+uid)
  const extMap = new Map<string, ExternalPluginRef>();
  for (const ref of data.external_plugins) {
    extMap.set(`${ref.format}:${ref.uid}`, ref);
  }
  for (const ref of derivedExtFx) {
    const key = `${ref.format}:${ref.uid}`;
    if (!extMap.has(key)) {
      extMap.set(key, ref);
    }
  }
  const externalPlugins = Array.from(extMap.values());
  const chainSummary = extractChainSummary(presetObj);

  const seenTags = new Set<string>();
  const normalizedTags: string[] = [];
  for (const t of data.tags) {
    const clean = t.trim().replace(/\s+/g, " ");
    const key = clean.toLowerCase();
    if (!clean || seenTags.has(key)) continue;
    seenTags.add(key);
    normalizedTags.push(clean);
    if (normalizedTags.length >= 3) break;
  }

  return {
    ok: true,
    value: {
      title: data.title,
      category: data.category,
      note: data.note,
      gear_meta: data.gear_meta,
      tags: normalizedTags,
      namstage_min_version: data.namstage_min_version,
      preset_obj: presetObj,
      preset_json_str: presetJsonStr,
      chain_summary: chainSummary,
      tone3000_refs: data.tone3000_refs,
      external_plugins: externalPlugins,
      has_external_plugins: externalPlugins.length > 0,
    },
    board_image_png_b64: data.board_image_png_b64,
  };
}

function summarizeChainArray(arr: unknown, chain: "a" | "b", out: ChainSummaryItem[]): void {
  if (!Array.isArray(arr)) return;
  for (const item of arr) {
    if (out.length >= 40) break;
    if (typeof item !== "object" || item === null || Array.isArray(item)) continue;
    const obj = item as Record<string, unknown>;
    const rawType = typeof obj.type === "string" ? obj.type : "";
    if (rawType === "core") {
      const amp = obj.amp as Record<string, unknown> | undefined;
      const cab = obj.cab as Record<string, unknown> | undefined;
      out.push({
        type: "amp",
        label: "Amp",
        enabled: typeof amp?.enabled === "boolean" ? amp.enabled : true,
        chain,
      });
      out.push({
        type: "cab",
        label: "Cab",
        enabled: typeof cab?.enabled === "boolean" ? cab.enabled : true,
        chain,
      });
      continue;
    }
    if (!rawType) continue;
    const labelBase = MODULE_LABELS[rawType] ?? rawType;
    let label = labelBase;
    let isMissingRisk = false;
    if (rawType === "ext_fx") {
      isMissingRisk = true;
      const ef = obj.ext_fx as Record<string, unknown> | undefined;
      if (ef && typeof ef.name === "string" && ef.name.trim()) {
        label = ef.name.trim().slice(0, 32);
      }
    }
    out.push({
      type: rawType,
      label,
      enabled: typeof obj.enabled === "boolean" ? obj.enabled : true,
      chain,
      ...(isMissingRisk ? { is_missing_risk: true } : {}),
    });
  }
}

export function extractChainSummary(presetObj: Record<string, unknown>): ChainSummaryItem[] {
  const out: ChainSummaryItem[] = [];
  summarizeChainArray(presetObj.chain, "a", out);
  if (presetObj.dual_enabled === true && Array.isArray(presetObj.chain_b)) {
    summarizeChainArray(presetObj.chain_b, "b", out);
  }
  return out;
}

const PNG_SIGNATURE = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);

const PNG_CRC_TABLE = (() => {
  const tbl = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) {
      c = (c & 1) !== 0 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    tbl[n] = c >>> 0;
  }
  return tbl;
})();

function pngCrc32(bytes: Uint8Array, start: number, end: number): number {
  let c = 0xffffffff;
  for (let i = start; i < end; i++) {
    c = (PNG_CRC_TABLE[(c ^ (bytes[i] ?? 0)) & 0xff] ?? 0) ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

function validatePngChunksAndCrc(
  bytes: Uint8Array,
): { ok: true } | { ok: false; code: string; message: string } {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let offset = 8;
  let chunkCount = 0;
  let sawIdat = false;
  let sawIend = false;
  while (offset < bytes.byteLength) {
    if (chunkCount > 512) {
      return { ok: false, code: "invalid_image", message: "PNG contains too many chunks." };
    }
    if (offset + 12 > bytes.byteLength) {
      return { ok: false, code: "invalid_image", message: "Truncated PNG chunk." };
    }
    const len = view.getUint32(offset, false);
    const chunkEnd = offset + 12 + len;
    if (chunkEnd > bytes.byteLength) {
      return { ok: false, code: "invalid_image", message: "Malformed PNG chunk length." };
    }
    const type = String.fromCharCode(
      bytes[offset + 4] ?? 0,
      bytes[offset + 5] ?? 0,
      bytes[offset + 6] ?? 0,
      bytes[offset + 7] ?? 0,
    );
    const storedCrc = view.getUint32(offset + 8 + len, false);
    const computedCrc = pngCrc32(bytes, offset + 4, offset + 8 + len);
    if (storedCrc !== computedCrc) {
      return { ok: false, code: "invalid_image", message: `Corrupt PNG CRC in ${type} chunk.` };
    }
    if (chunkCount === 0 && type !== "IHDR") {
      return { ok: false, code: "invalid_image", message: "PNG must begin with IHDR." };
    }
    if (type === "IDAT") sawIdat = true;
    if (type === "IEND") {
      if (len !== 0 || chunkEnd !== bytes.byteLength) {
        return { ok: false, code: "invalid_image", message: "Unexpected trailing data after PNG IEND." };
      }
      sawIend = true;
      break;
    }
    offset = chunkEnd;
    chunkCount++;
  }
  if (!sawIdat || !sawIend) {
    return { ok: false, code: "invalid_image", message: "PNG is missing required IDAT or IEND chunk." };
  }
  return { ok: true };
}

export function validatePngThumbnail(
  bytes: Uint8Array,
): { ok: true; width: number; height: number } | { ok: false; code: string; message: string } {
  if (bytes.byteLength === 0) {
    return { ok: false, code: "invalid_image", message: "Board thumbnail PNG is empty." };
  }
  if (bytes.byteLength > MAX_BOARD_PNG_BYTES) {
    return {
      ok: false,
      code: "image_too_large",
      message: `Board thumbnail exceeds the ${MAX_BOARD_PNG_BYTES} byte limit.`,
    };
  }
  // Minimum PNG header: 8 sig + 4 len + 4 "IHDR" + 13 IHDR data + 4 CRC = 33 bytes
  if (bytes.byteLength < 33) {
    return { ok: false, code: "invalid_image", message: "Only valid PNG thumbnails are allowed." };
  }
  for (let i = 0; i < PNG_SIGNATURE.length; i++) {
    if (bytes[i] !== PNG_SIGNATURE[i]) {
      return {
        ok: false,
        code: "invalid_image",
        message: "Only valid PNG thumbnails are allowed (invalid PNG signature).",
      };
    }
  }
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const ihdrLen = view.getUint32(8, false);
  const ihdrType = String.fromCharCode(bytes[12] ?? 0, bytes[13] ?? 0, bytes[14] ?? 0, bytes[15] ?? 0);
  if (ihdrLen !== 13 || ihdrType !== "IHDR") {
    return {
      ok: false,
      code: "invalid_image",
      message: "Invalid PNG header (missing IHDR chunk).",
    };
  }
  const width = view.getUint32(16, false);
  const height = view.getUint32(20, false);
  if (width !== BOARD_PNG_WIDTH || height !== BOARD_PNG_HEIGHT) {
    return {
      ok: false,
      code: "invalid_image_dimensions",
      message: `Board thumbnail must be ${BOARD_PNG_WIDTH}x${BOARD_PNG_HEIGHT} pixels (got ${width}x${height}).`,
    };
  }
  const bitDepth = bytes[24] ?? 0;
  const colorType = bytes[25] ?? 255;
  const validBitDepths: Record<number, number[]> = {
    0: [1, 2, 4, 8, 16],
    2: [8, 16],
    3: [1, 2, 4, 8],
    4: [8, 16],
    6: [8, 16],
  };
  const allowedDepths = validBitDepths[colorType];
  if (!allowedDepths || !allowedDepths.includes(bitDepth)) {
    return {
      ok: false,
      code: "invalid_image",
      message: "Invalid PNG IHDR color type or bit depth.",
    };
  }
  const compressionMethod = bytes[26] ?? 255;
  const filterMethod = bytes[27] ?? 255;
  const interlaceMethod = bytes[28] ?? 255;
  if (compressionMethod !== 0 || filterMethod !== 0 || (interlaceMethod !== 0 && interlaceMethod !== 1)) {
    return {
      ok: false,
      code: "invalid_image",
      message: "Invalid PNG IHDR compression, filter, or interlace method.",
    };
  }
  // Verify trailing IEND chunk (length 0 + "IEND" + 4-byte CRC)
  if (bytes.byteLength < 45) {
    return { ok: false, code: "invalid_image", message: "Truncated PNG thumbnail." };
  }
  const iendOffset = bytes.byteLength - 12;
  const iendLen = view.getUint32(iendOffset, false);
  const iendType = String.fromCharCode(
    bytes[iendOffset + 4] ?? 0,
    bytes[iendOffset + 5] ?? 0,
    bytes[iendOffset + 6] ?? 0,
    bytes[iendOffset + 7] ?? 0,
  );
  if (iendLen !== 0 || iendType !== "IEND") {
    return { ok: false, code: "invalid_image", message: "Malformed PNG thumbnail (missing IEND chunk)." };
  }
  const chunkCheck = validatePngChunksAndCrc(bytes);
  if (!chunkCheck.ok) return chunkCheck;
  return { ok: true, width, height };
}

export const MAX_AVATAR_PNG_BYTES = 256 * 1024;

export function validateAvatarPng(
  bytes: Uint8Array,
): { ok: true; width: number; height: number } | { ok: false; code: string; message: string } {
  if (bytes.byteLength === 0 || bytes.byteLength > MAX_AVATAR_PNG_BYTES) {
    return {
      ok: false,
      code: "image_too_large",
      message: `Avatar PNG must be under ${MAX_AVATAR_PNG_BYTES} bytes.`,
    };
  }
  if (bytes.byteLength < 45) {
    return { ok: false, code: "invalid_image", message: "Invalid PNG avatar." };
  }
  for (let i = 0; i < PNG_SIGNATURE.length; i++) {
    if (bytes[i] !== PNG_SIGNATURE[i]) {
      return { ok: false, code: "invalid_image", message: "Only valid PNG avatars are allowed." };
    }
  }
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const ihdrLen = view.getUint32(8, false);
  const ihdrType = String.fromCharCode(bytes[12] ?? 0, bytes[13] ?? 0, bytes[14] ?? 0, bytes[15] ?? 0);
  if (ihdrLen !== 13 || ihdrType !== "IHDR") {
    return { ok: false, code: "invalid_image", message: "Invalid PNG header." };
  }
  const width = view.getUint32(16, false);
  const height = view.getUint32(20, false);
  if (width < 32 || height < 32 || width > 512 || height > 512) {
    return {
      ok: false,
      code: "invalid_image_dimensions",
      message: "Avatar PNG must be between 32x32 and 512x512 pixels.",
    };
  }
  const bitDepth = bytes[24] ?? 0;
  const colorType = bytes[25] ?? 255;
  const validBitDepths: Record<number, number[]> = {
    0: [1, 2, 4, 8, 16],
    2: [8, 16],
    3: [1, 2, 4, 8],
    4: [8, 16],
    6: [8, 16],
  };
  const allowedDepths = validBitDepths[colorType];
  if (!allowedDepths || !allowedDepths.includes(bitDepth)) {
    return { ok: false, code: "invalid_image", message: "Invalid avatar PNG color type or bit depth." };
  }
  const compressionMethod = bytes[26] ?? 255;
  const filterMethod = bytes[27] ?? 255;
  const interlaceMethod = bytes[28] ?? 255;
  if (compressionMethod !== 0 || filterMethod !== 0 || (interlaceMethod !== 0 && interlaceMethod !== 1)) {
    return { ok: false, code: "invalid_image", message: "Invalid avatar PNG header flags." };
  }
  const iendOffset = bytes.byteLength - 12;
  const iendLen = view.getUint32(iendOffset, false);
  const iendType = String.fromCharCode(
    bytes[iendOffset + 4] ?? 0,
    bytes[iendOffset + 5] ?? 0,
    bytes[iendOffset + 6] ?? 0,
    bytes[iendOffset + 7] ?? 0,
  );
  if (iendLen !== 0 || iendType !== "IEND") {
    return { ok: false, code: "invalid_image", message: "Malformed PNG avatar (missing IEND)." };
  }
  const chunkCheck = validatePngChunksAndCrc(bytes);
  if (!chunkCheck.ok) return chunkCheck;
  return { ok: true, width, height };
}
