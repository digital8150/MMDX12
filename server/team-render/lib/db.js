import { DatabaseSync } from 'node:sqlite';
import fs from 'node:fs';
import path from 'node:path';

export function openDb(file) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const db = new DatabaseSync(file);
  db.exec(`PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;
    CREATE TABLE IF NOT EXISTS teams(id TEXT PRIMARY KEY,name TEXT NOT NULL,join_code TEXT UNIQUE NOT NULL,created INTEGER NOT NULL,last_access INTEGER NOT NULL);
    CREATE TABLE IF NOT EXISTS tokens(hash TEXT PRIMARY KEY,team_id TEXT NOT NULL REFERENCES teams(id) ON DELETE CASCADE,role TEXT NOT NULL,worker_id TEXT);
    CREATE TABLE IF NOT EXISTS workers(id TEXT PRIMARY KEY,team_id TEXT NOT NULL REFERENCES teams(id) ON DELETE CASCADE,name TEXT NOT NULL,gpu TEXT NOT NULL,caps TEXT NOT NULL,app_version TEXT NOT NULL,last_seen INTEGER NOT NULL);
    CREATE TABLE IF NOT EXISTS memberships(team_id TEXT NOT NULL REFERENCES teams(id) ON DELETE CASCADE,sha TEXT NOT NULL,size INTEGER NOT NULL,last_access INTEGER NOT NULL,result INTEGER NOT NULL DEFAULT 0,job_id TEXT,PRIMARY KEY(team_id,sha));
    CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY,team_id TEXT NOT NULL REFERENCES teams(id) ON DELETE CASCADE,manifest TEXT NOT NULL,app_version TEXT NOT NULL,requires TEXT NOT NULL,state TEXT NOT NULL,created INTEGER NOT NULL,finished INTEGER);
    CREATE TABLE IF NOT EXISTS segments(job_id TEXT NOT NULL REFERENCES jobs(id) ON DELETE CASCADE,idx INTEGER NOT NULL,start INTEGER NOT NULL,end INTEGER NOT NULL,preroll INTEGER NOT NULL,state TEXT NOT NULL,worker_id TEXT,lease_id TEXT,lease_until INTEGER,progress REAL NOT NULL DEFAULT 0,attempts INTEGER NOT NULL DEFAULT 0,error TEXT,result TEXT,last_fail_worker TEXT,last_fail_at INTEGER,PRIMARY KEY(job_id,idx));
    CREATE INDEX IF NOT EXISTS workers_team ON workers(team_id); CREATE INDEX IF NOT EXISTS jobs_team ON jobs(team_id);`);
  return db;
}

export function transaction(db, fn) {
  db.exec('BEGIN IMMEDIATE');
  try { const value = fn(); db.exec('COMMIT'); return value; }
  catch (e) { db.exec('ROLLBACK'); throw e; }
}
