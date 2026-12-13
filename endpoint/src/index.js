// Capture endpoint. Device POSTs audio with X-Token.
// Replies at once, then transcribes (Whisper large v3 turbo, English) and emails in the background.
// Email: From "Cappy", subject = start of the transcript.
import { EmailMessage } from "cloudflare:email";

function encodeHeader(s) {
  if (/^[\x20-\x7e]*$/.test(s)) return s;
  const bytes = new TextEncoder().encode(s);
  let bin = ""; for (const b of bytes) bin += String.fromCharCode(b);
  return "=?UTF-8?B?" + btoa(bin) + "?=";
}

function subjectFrom(text) {
  const t = text.replace(/\s+/g, " ").trim();
  const MAX = 60;
  if (t.length <= MAX) return t;
  let cut = t.slice(0, MAX);
  const sp = cut.lastIndexOf(" ");
  if (sp > 30) cut = cut.slice(0, sp);
  return cut.replace(/[\s,.;:!?-]+$/, "") + "...";
}

function rawEmail(from, to, subject, text) {
  return ["From: Cappy <" + from + ">", "To: " + to, "Subject: " + encodeHeader(subject),
    "Message-ID: <" + crypto.randomUUID() + "@" + from.split("@")[1] + ">", "Date: " + new Date().toUTCString(),
    "MIME-Version: 1.0", "Content-Type: text/plain; charset=utf-8", "", text].join("\r\n");
}

async function sendMail(env, subject, body) {
  await env.SEB.send(new EmailMessage(env.FROM_ADDR, env.TO_ADDR, rawEmail(env.FROM_ADDR, env.TO_ADDR, subject, body)));
}

function toBase64(buf) {
  const bytes = new Uint8Array(buf);
  let bin = "";
  for (let i = 0; i < bytes.length; i += 0x8000) bin += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return btoa(bin);
}

// Whisper sometimes "hears" a phrase looping in near-silence. Flag text that is mostly one repeat.
function looksGarbled(text) {
  const words = text.toLowerCase().split(/\s+/).filter(Boolean);
  if (words.length < 12) return false;
  return new Set(words).size / words.length < 0.25;
}

async function transcribe(env, audio) {
  try {
    const r = await env.AI.run("@cf/openai/whisper-large-v3-turbo", {
      audio: toBase64(audio), language: "en", vad_filter: true, condition_on_previous_text: false,
    });
    return (r.text || "").trim();
  } catch (err) {
    console.error("turbo failed, falling back", String(err));
    const r = await env.AI.run("@cf/openai/whisper", { audio: [...new Uint8Array(audio)] });
    return (r.text || "").trim();
  }
}

async function transcribeAndEmail(env, audio) {
  try {
    const text = await transcribe(env, audio);
    let body = text || "(no speech detected)";
    let subject = subjectFrom(body);
    if (text && looksGarbled(text)) { subject = "(garbled?) " + subject; body = "Whisper may have misheard silence or noise:\n\n" + body; }
    await sendMail(env, subject, body);
    console.log("sent", audio.byteLength, "bytes,", text.length, "chars");
  } catch (err) {
    console.error("transcribe/email failed", String(err));
    try { await sendMail(env, "Capture FAILED to transcribe", "Cappy uploaded " + audio.byteLength + " bytes but transcription or email failed: " + String(err)); }
    catch (e2) { console.error("fallback email failed", String(e2)); }
  }
}

export default {
  async fetch(request, env, ctx) {
    if (request.method !== "POST") return new Response("post only", { status: 405 });
    if (request.headers.get("X-Token") !== env.TOKEN) return new Response("nope", { status: 401 });
    const audio = await request.arrayBuffer();
    if (audio.byteLength === 0) return new Response("no audio", { status: 400 });
    ctx.waitUntil(transcribeAndEmail(env, audio));
    return Response.json({ ok: true, queued: true, text: "" });
  },
};
