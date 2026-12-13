import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { openDb } from './db.js';
import { RateLimits } from './rate-limit.js';
import { createRouter } from './router.js';
import { sweep } from './sweep.js';

const here = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
export function configFromEnv(env = process.env) {
  const num = (key, fallback) => Number.isFinite(Number(env[key])) && env[key] !== undefined ? Number(env[key]) : fallback;
  return {
    host: env.TEAM_HOST || '127.0.0.1', port: num('TEAM_PORT',4100),
    dataDir: path.resolve(env.TEAM_DATA_DIR || path.join(here,'data')),
    trustProxy: env.TEAM_TRUST_PROXY === '1', quotaBytes:num('TEAM_QUOTA_BYTES',50*1024**3),
    minFreeBytes:num('TEAM_MIN_FREE_BYTES',20*1024**3), maxBlobBytes:num('TEAM_MAX_BLOB_BYTES',8*1024**3),
    leaseMs:num('TEAM_LEASE_MS',90000),
  };
}

export function createApp(config, options = {}) {
  fs.mkdirSync(config.dataDir,{recursive:true}); fs.mkdirSync(path.join(config.dataDir,'blobs'),{recursive:true});
  const db=options.db || openDb(path.join(config.dataDir,'metadata.sqlite'));
  const now=options.now || (()=>Date.now());
  const rates=new RateLimits(now,config.trustProxy);
  const router=createRouter(config,db,rates,now);
  const server=http.createServer((req,res)=>void router(req,res).catch(e=>{console.error(`request error ${e.message}`);res.destroy();}));
  const timer=options.noSweep?null:setInterval(()=>{try{sweep({db,dataDir:config.dataDir,now});}catch(e){console.error(`sweep error ${e.message}`);}},3600000);
  timer?.unref();
  return {server,db,close:()=>{if(timer)clearInterval(timer);db.close();},sweep:()=>sweep({db,dataDir:config.dataDir,now})};
}

