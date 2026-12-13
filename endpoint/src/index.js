// Capture endpoint. Device POSTs audio with X-Token.
// Replies at once, then transcribes (Whisper) and emails in the background.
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

async function transcribeAndEmail(env, audio) {
  try {
    const result = await env.AI.run("@cf/openai/whisper", { audio: [...new Uint8Array(audio)] });
    const body = result.text && result.text.trim() ? result.text.trim() : "(no speech detected)";
    await sendMail(env, subjectFrom(body), body);
    console.log("sent", audio.byteLength, "bytes");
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
