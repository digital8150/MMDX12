import fs from 'node:fs';
import path from 'node:path';
import { createHash, randomUUID } from 'node:crypto';
import { pipeline } from 'node:stream/promises';
import { createWriteStream } from 'node:fs';
import { fail } from './json.js';

export const validSha = s => /^[a-f0-9]{64}$/.test(s);
export const blobPath = (dir, sha) => path.join(dir, 'blobs', sha.slice(0, 2), sha);

export async function receiveBlob(req, dataDir, sha, maxBytes, minFreeBytes) {
  const n = Number(req.headers['content-length']);
  if (!Number.isSafeInteger(n) || n < 0) fail(400, 'content_length_required');
  if (n > maxBytes) fail(413, 'too_large');
  const stat = fs.statfsSync(dataDir);
  if (stat.bavail * stat.bsize < minFreeBytes) fail(507, 'disk_full');
  const tmp = path.join(dataDir, `.upload-${randomUUID()}`);
  const hash = createHash('sha256'); let count = 0;
  const sink = createWriteStream(tmp, { flags: 'wx' });
  try {
    for await (const chunk of req) {
      count += chunk.length;
      if (count > n || count > maxBytes) fail(count > maxBytes ? 413 : 400, count > maxBytes ? 'too_large' : 'size_mismatch');
      hash.update(chunk);
      if (!sink.write(chunk)) await new Promise((resolve, reject) => { sink.once('drain', resolve); sink.once('error', reject); });
    }
    await new Promise((resolve, reject) => sink.end(e => e ? reject(e) : resolve()));
    if (count !== n) fail(400, 'size_mismatch');
    if (hash.digest('hex') !== sha) fail(400, 'hash_mismatch');
    return { tmp, size: count };
  } catch (e) { sink.destroy(); try { fs.unlinkSync(tmp); } catch {} throw e; }
}

export function installBlob(tmp, dataDir, sha) {
  const dest = blobPath(dataDir, sha); fs.mkdirSync(path.dirname(dest), { recursive: true });
  if (fs.existsSync(dest)) { fs.unlinkSync(tmp); return; }
  try { fs.renameSync(tmp, dest); }
  catch (e) { if (fs.existsSync(dest)) { fs.unlinkSync(tmp); return; } throw e; }
}

export function serveBlob(req, res, file) {
  const st = fs.statSync(file); let start = 0, end = st.size - 1, status = 200;
  const range = req.headers.range;
  if (range) {
    const m = /^bytes=(\d+)-(\d*)$/.exec(range);
    if (!m) { res.writeHead(416, { 'Content-Range': `bytes */${st.size}` }); return res.end(); }
    start = Number(m[1]); end = m[2] ? Number(m[2]) : end;
    if (start >= st.size || end < start || end >= st.size) { res.writeHead(416, { 'Content-Range': `bytes */${st.size}` }); return res.end(); }
    status = 206;
  }
  if (st.size === 0) { res.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Content-Length': 0, 'Accept-Ranges': 'bytes' }); return res.end(); }
  const headers = { 'Content-Type': 'application/octet-stream', 'Content-Length': end - start + 1, 'Accept-Ranges': 'bytes' };
  if (status === 206) headers['Content-Range'] = `bytes ${start}-${end}/${st.size}`;
  res.writeHead(status, headers);
  if (req.method === 'HEAD') return res.end();
  pipeline(fs.createReadStream(file, { start, end }), res).catch(() => res.destroy());
}
