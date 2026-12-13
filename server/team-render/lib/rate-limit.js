export class RateLimits {
  constructor(now = () => Date.now(), trustProxy = false) { this.now = now; this.trustProxy = trustProxy; this.buckets = new Map(); this.checks = 0; }
  ip(req) {
    if (this.trustProxy) return (req.headers['x-real-ip'] || req.headers['x-forwarded-for']?.split(',')[0]?.trim() || req.socket.remoteAddress || 'unknown').toString();
    return req.socket.remoteAddress || 'unknown';
  }
  check(req, key, max, windowMs) {
    const id = `${key}:${this.ip(req)}`, now = this.now();
    const recent = (this.buckets.get(id) || []).filter(t => t > now - windowMs);
    if (recent.length >= max) throw Object.assign(new Error('rate_limited'), { status: 429 });
    recent.push(now); this.buckets.set(id, recent);
    // forget idle addresses now and then (the longest window is one hour)
    if (++this.checks % 1000 === 0) for (const [k, v] of this.buckets) if (!v.length || v[v.length - 1] <= now - 3600000) this.buckets.delete(k);
  }
}
