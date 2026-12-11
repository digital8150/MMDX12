import { createHash, randomBytes } from 'node:crypto';

export const hashToken = value => createHash('sha256').update(value).digest('hex');
export const newToken = () => randomBytes(32).toString('base64url');
const alphabet = '0123456789ABCDEFGHJKMNPQRSTVWXYZ';
export function newJoinCode() {
  const bytes = randomBytes(12);
  return [...bytes].map(x => alphabet[x & 31]).join('').match(/.{1,4}/g).join('-');
}
// What a user types ("abcd efgh-ijkl", lower case, I/L for 1, O for 0) -> the stored XXXX-XXXX-XXXX form; null if malformed.
export function normalizeJoinCode(input) {
  if (typeof input !== 'string') return null;
  const raw = input.toUpperCase().replace(/[\s-]/g, '').replace(/[IL]/g, '1').replace(/O/g, '0');
  if (!/^[0-9A-HJKMNP-TV-Z]{12}$/.test(raw)) return null;
  return raw.match(/.{4}/g).join('-');
}
export function authorize(db, req, teamId, ownerOnly = false) {
  const raw = /^Bearer ([A-Za-z0-9_-]+)$/.exec(req.headers.authorization || '')?.[1];
  if (!raw) throw Object.assign(new Error('unauthorized'), { status: 401 });
  const token = db.prepare('SELECT * FROM tokens WHERE hash=?').get(hashToken(raw));
  if (!token) throw Object.assign(new Error('unauthorized'), { status: 401 });
  if (token.team_id !== teamId) throw Object.assign(new Error('forbidden'), { status: 403 });
  if (ownerOnly && token.role !== 'owner') throw Object.assign(new Error('forbidden'), { status: 403 });
  return token;
}
