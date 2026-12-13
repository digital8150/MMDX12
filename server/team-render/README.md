# MMDX12 Team Render server

Requires Node.js 22.13 or newer (`node:sqlite` without a flag). No npm dependencies are used.

```sh
cd server/team-render
npm test
node server.js
```

The service listens on `127.0.0.1:4100` by default. Data and SQLite metadata are stored under `./data` relative to this service directory.

| Environment variable | Default | Purpose |
| --- | --- | --- |
| `TEAM_HOST` | `127.0.0.1` | Listen address |
| `TEAM_PORT` | `4100` | Listen port |
| `TEAM_DATA_DIR` | `./data` | Blob and metadata directory |
| `TEAM_TRUST_PROXY` | unset | Set to `1` to use `X-Real-IP` or the first `X-Forwarded-For` value for rate limits |
| `TEAM_QUOTA_BYTES` | `53687091200` | Per-team blob membership quota |
| `TEAM_MIN_FREE_BYTES` | `21474836480` | Minimum free space required before blob uploads |
| `TEAM_MAX_BLOB_BYTES` | `8589934592` | Maximum upload size |
| `TEAM_LEASE_MS` | `90000` | Segment lease duration |

Example nginx location:

```nginx
location /api/team/v1/ {
    proxy_pass http://127.0.0.1:4100/api/team/v1/;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_buffering off;
    client_max_body_size 0;
    proxy_request_buffering off;
    proxy_read_timeout 3600s;
}
```

Run under pm2 with `pm2 start ecosystem.config.cjs` (set `TEAM_DATA_DIR` to a persistent folder outside the code).
