import fs from 'node:fs';
import path from 'node:path';
import { transaction } from './db.js';
import { blobPath } from './blobs.js';

export function sweep({ db, dataDir, now = () => Date.now() }) {
  const t = now();
  transaction(db, () => {
    db.prepare('DELETE FROM memberships WHERE result=0 AND last_access <= ?').run(t - 30 * 86400000);
    db.prepare('DELETE FROM memberships WHERE result=1 AND last_access <= ?').run(t - 3 * 86400000);
    const oldTeams = db.prepare('SELECT id FROM teams WHERE last_access <= ?').all(t - 30 * 86400000);
    for (const x of oldTeams) db.prepare('DELETE FROM teams WHERE id=?').run(x.id);
    db.prepare("DELETE FROM jobs WHERE state IN ('done','failed','cancelled') AND finished <= ?").run(t - 7 * 86400000);
    db.prepare('UPDATE segments SET state=\'pending\',worker_id=NULL,lease_id=NULL,lease_until=NULL,progress=0 WHERE state=\'leased\' AND lease_until <= ?').run(t);
  });
  // Resumable uploads nobody finished within a day.
  const uploads = path.join(dataDir, 'uploads');
  if (fs.existsSync(uploads)) for (const name of fs.readdirSync(uploads)) {
    const file = path.join(uploads, name);
    try { if (fs.statSync(file).mtimeMs <= t - 86400000) fs.unlinkSync(file); } catch {}
  }
  const keep = new Set(db.prepare('SELECT sha FROM memberships').all().map(x => x.sha));
  const root = path.join(dataDir, 'blobs');
  if (fs.existsSync(root)) for (const prefix of fs.readdirSync(root)) {
    const folder = path.join(root, prefix);
    if (!fs.statSync(folder).isDirectory()) continue;
    for (const sha of fs.readdirSync(folder)) if (!keep.has(sha)) { try { fs.unlinkSync(blobPath(dataDir, sha)); } catch {} }
    try { if (!fs.readdirSync(folder).length) fs.rmdirSync(folder); } catch {}
  }
}
