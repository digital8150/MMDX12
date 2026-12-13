// Entry point (node server.js, pm2). The service itself lives in lib/app.js so tests can import it without starting it.
import { configFromEnv, createApp } from './lib/app.js';

const config = configFromEnv(), app = createApp(config);
app.server.listen(config.port, config.host, () => console.log(`team render listening on ${config.host}:${config.port}`));
const stop = () => app.server.close(() => { app.close(); process.exit(0); });
process.on('SIGINT', stop); process.on('SIGTERM', stop);
