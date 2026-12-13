import fs from 'node:fs';
import path from 'node:path';
import { randomUUID } from 'node:crypto';
import { authorize, hashToken, newJoinCode, newToken, normalizeJoinCode } from './auth.js';
import { fail, readJson, sendJson } from './json.js';
import { validSha, blobPath, receiveBlob, installBlob, serveBlob, kMaxPartBytes, partPath, partSize, appendPart, hashFile } from './blobs.js';
import { transaction } from './db.js';

const idOk = s => /^[A-Za-z0-9_-]{1,80}$/.test(s || '');
const bool = x => x === true;
const caps = x => ({ dxr: bool(x?.dxr), dlss: bool(x?.dlss) });
const bad = code => fail(400, code);
function routeTemplate(pathname) {
  const p=pathname.split('/').filter(Boolean);
  if(p.slice(0,3).join('/')!=='api/team/v1') return '/:unmatched';
  const r=p.slice(3);
  if(r.join('/')==='health') return '/api/team/v1/health';
  if(r[0]==='teams'&&r.length===1) return '/api/team/v1/teams';
  if(r[0]==='teams'&&r[1]==='join'&&r.length===2) return '/api/team/v1/teams/join';
  if(r[0]==='teams'&&r.length===2) return '/api/team/v1/teams/:team';
  if(r[0]==='teams'&&r[1]&&r[2]==='rotate-code') return '/api/team/v1/teams/:team/rotate-code';
  if(r[0]==='teams'&&r[1]&&r[2]==='workers'&&r.length===4) return '/api/team/v1/teams/:team/workers/:worker';
  if(r[0]==='teams'&&r[1]&&r[2]==='blobs'&&r[3]==='missing') return '/api/team/v1/teams/:team/blobs/missing';
  if(r[0]==='teams'&&r[1]&&r[2]==='blobs'&&r.length===4) return '/api/team/v1/teams/:team/blobs/:sha';
  if(r[0]==='teams'&&r[1]&&r[2]==='blobs'&&r[4]==='parts') return '/api/team/v1/teams/:team/blobs/:sha/parts';
  if(r[0]==='teams'&&r[1]&&r[2]==='claim') return '/api/team/v1/teams/:team/claim';
  if(r[0]==='teams'&&r[1]&&r[2]==='jobs'&&r.length===3) return '/api/team/v1/teams/:team/jobs';
  if(r[0]==='teams'&&r[1]&&r[2]==='jobs'&&r[4]==='cancel') return '/api/team/v1/teams/:team/jobs/:job/cancel';
  if(r[0]==='teams'&&r[1]&&r[2]==='jobs'&&r[4]==='segments') return '/api/team/v1/teams/:team/jobs/:job/segments/:index/:action';
  if(r[0]==='teams'&&r[1]&&r[2]==='jobs'&&r.length===4) return '/api/team/v1/teams/:team/jobs/:job';
  return '/api/team/v1/:route';
}

export function createRouter(config, db, rates, now = () => Date.now()) {
  const prefix = '/api/team/v1';
  const writing = new Set();   // resumable upload files with a request in progress
  const run = async (req, res) => {
    const start = performance.now(); let route = '/:unmatched';
    res.once('finish', () => console.log(`${req.method} ${route} ${res.statusCode} ${Math.round(performance.now() - start)}ms`));
    try {
      let url, parts;
      try {
        url = new URL(req.url, 'http://localhost');
        parts = url.pathname.slice(prefix.length).split('/').filter(Boolean).map(decodeURIComponent);
      } catch { bad('invalid_url'); }
      route = routeTemplate(url.pathname);
      if (req.method === 'GET' && url.pathname === `${prefix}/health`) return sendJson(res, 200, { ok: true, version: '1' });
      if (!url.pathname.startsWith(prefix + '/')) return sendJson(res, 404, { error: 'not_found' });
      if (parts.length === 1 && parts[0] === 'teams' && req.method === 'POST') {
        rates.check(req, 'create', 10, 3600000); const body = await readJson(req);
        const teamId = randomUUID(), ownerToken = newToken(), code = newJoinCode(), t = now();
        db.prepare('INSERT INTO teams VALUES(?,?,?,?,?)').run(teamId, typeof body.name === 'string' ? body.name.slice(0,100) : 'Team', code, t, t);
        db.prepare('INSERT INTO tokens VALUES(?,?,?,NULL)').run(hashToken(ownerToken), teamId, 'owner');
        return sendJson(res, 201, { teamId, joinCode: code, ownerToken });
      }
      if (parts.join('/') === 'teams/join' && req.method === 'POST') {
        rates.check(req, 'join', 20, 600000); const body = await readJson(req);
        if (typeof body.joinCode !== 'string' || typeof body.name !== 'string' || typeof body.appVersion !== 'string' || typeof body.gpu !== 'string') bad('invalid_join');
        const code = normalizeJoinCode(body.joinCode); const team = code && db.prepare('SELECT * FROM teams WHERE join_code=?').get(code);
        if (!team) bad('bad_code');
        const workerId = randomUUID(), workerToken = newToken(), t = now();
        db.prepare('INSERT INTO workers VALUES(?,?,?,?,?,?,?)').run(workerId, team.id, body.name.slice(0,100), body.gpu.slice(0,200), JSON.stringify(caps(body.caps)), body.appVersion.slice(0,100), t);
        db.prepare('INSERT INTO tokens VALUES(?,?,?,?)').run(hashToken(workerToken), team.id, 'worker', workerId);
        db.prepare('UPDATE teams SET last_access=? WHERE id=?').run(t, team.id);
        return sendJson(res, 201, { teamId: team.id, workerId, workerToken });
      }
      if (parts[0] !== 'teams' || parts.length < 2) return sendJson(res, 404, { error: 'not_found' });
      if (!idOk(parts[1])) bad('invalid_id');
      const teamId = parts[1];
      if (parts[2] === 'jobs' && parts.length >= 4 && !idOk(parts[3])) bad('invalid_id');
      const team = db.prepare('SELECT * FROM teams WHERE id=?').get(teamId); if (!team) fail(404, 'not_found');
      const isTeamRoot = parts.length === 2;
      let auth;
      if (!(isTeamRoot && req.method === 'DELETE')) auth = authorize(db, req, teamId,
        (isTeamRoot && req.method === 'GET') || parts[2] === 'rotate-code' ||
        (parts[2] === 'workers' && req.method === 'DELETE') ||
        (parts[2] === 'jobs' && ((parts.length === 3 && req.method === 'POST') || (parts.length === 4 && (req.method === 'GET' || req.method === 'DELETE')) || (parts.length === 5 && parts[4] === 'cancel'))));
      else auth = authorize(db, req, teamId, true);
      db.prepare('UPDATE teams SET last_access=? WHERE id=?').run(now(), teamId);
      if (isTeamRoot && req.method === 'GET') {
        const workers = db.prepare('SELECT * FROM workers WHERE team_id=?').all(teamId).map(w => {
          const lease = db.prepare("SELECT j.id job_id,s.idx,s.progress FROM segments s JOIN jobs j ON j.id=s.job_id WHERE j.team_id=? AND s.worker_id=? AND s.state='leased' AND s.lease_until>? LIMIT 1").get(teamId,w.id,now());
          const state = now() - w.last_seen > 60000 ? 'offline' : lease ? 'rendering' : 'idle';
          return { workerId:w.id,name:w.name,gpu:w.gpu,caps:JSON.parse(w.caps),appVersion:w.app_version,lastSeen:w.last_seen,state,jobId:lease?.job_id ?? null,segment:lease?.idx ?? null,progress:lease?.progress ?? 0 };
        });
        const jobs = db.prepare('SELECT id jobId,state,created createdAt FROM jobs WHERE team_id=?').all(teamId);
        return sendJson(res, 200, { teamId,name:team.name,joinCode:team.join_code,workers,jobs });
      }
      if (isTeamRoot && req.method === 'DELETE') {
        db.prepare('DELETE FROM teams WHERE id=?').run(teamId); return sendJson(res,200,{ok:true});
      }
      if (parts[2] === 'rotate-code' && req.method === 'POST') {
        let code; do { code = newJoinCode(); } while (db.prepare('SELECT 1 FROM teams WHERE join_code=?').get(code));
        db.prepare('UPDATE teams SET join_code=? WHERE id=?').run(code,teamId); return sendJson(res,200,{joinCode:code});
      }
      if (parts[2] === 'workers' && parts.length === 4 && req.method === 'DELETE') {
        const wid=parts[3]; if(!idOk(wid)) bad('invalid_id');
        transaction(db,()=>{
          if(!db.prepare('DELETE FROM workers WHERE id=? AND team_id=?').run(wid,teamId).changes) fail(404,'not_found');
          db.prepare('DELETE FROM tokens WHERE worker_id=? AND team_id=?').run(wid,teamId);
          db.prepare("UPDATE segments SET state='pending',worker_id=NULL,lease_id=NULL,lease_until=NULL,progress=0 WHERE worker_id=? AND state='leased'").run(wid);
        });
        return sendJson(res,200,{ok:true});
      }
      if (parts[2] === 'blobs' && parts.length === 4 && parts[3] === 'missing' && req.method === 'POST') {
        const body=await readJson(req); if (!Array.isArray(body.hashes)||body.hashes.length>5000||body.hashes.some(x=>!validSha(x))) bad('invalid_hashes');
        const missing=[]; const upd=db.prepare('UPDATE memberships SET last_access=? WHERE team_id=? AND sha=?');
        for (const sha of body.hashes) { const result=upd.run(now(),teamId,sha); if (!result.changes) missing.push(sha); }
        return sendJson(res,200,{missing});
      }
      if (parts[2] === 'blobs' && parts.length === 4 && parts[3] !== 'missing' && !validSha(parts[3])) bad('invalid_sha');
      // Installs a received, verified blob file as this team's member (quota checked); true when it already was one.
      const install=(tmp,size,sha)=>{
        let existed=false;
        try { transaction(db,()=>{
          const old=db.prepare('SELECT * FROM memberships WHERE team_id=? AND sha=?').get(teamId,sha); existed=!!old;
          const used=db.prepare('SELECT COALESCE(SUM(size),0) n FROM memberships WHERE team_id=?').get(teamId).n;
          if (!old && used + size > config.quotaBytes) fail(507,'quota');
          installBlob(tmp,config.dataDir,sha);
          db.prepare(`INSERT INTO memberships(team_id,sha,size,last_access,result,job_id) VALUES(?,?,?,?,0,NULL)
            ON CONFLICT(team_id,sha) DO UPDATE SET last_access=excluded.last_access`).run(teamId,sha,size,now());
        }); } catch(e) { try { fs.unlinkSync(tmp); } catch {} throw e; }
        return existed;
      };
      if (parts[2] === 'blobs' && parts.length === 5 && parts[4] === 'parts' && validSha(parts[3]) && req.method === 'PUT') {
        const sha=parts[3], offset=Number(url.searchParams.get('offset')), total=Number(url.searchParams.get('total'));
        if (!Number.isSafeInteger(offset)||offset<0||!Number.isSafeInteger(total)||total<=0||offset>=total) bad('invalid_part');
        if (total>config.maxBlobBytes) fail(413,'too_large');
        const n=Number(req.headers['content-length']);
        if (!Number.isSafeInteger(n)||n<=0||n>kMaxPartBytes||offset+n>total) bad('invalid_part');
        const file=partPath(config.dataDir,teamId,sha,total);
        // the last part's answer can be lost: a blob the team already holds needs nothing more
        const held=db.prepare('SELECT size FROM memberships WHERE team_id=? AND sha=?').get(teamId,sha);
        if (held&&held.size===total&&fs.existsSync(blobPath(config.dataDir,sha))) { req.resume(); return sendJson(res,200,{ok:true,have:total}); }
        // held from the size check through append, hash and install: nobody else writes this file meanwhile
        if (writing.has(file)) { req.resume(); return sendJson(res,503,{error:'busy'}); }
        writing.add(file);
        try {
          const have=partSize(file);
          if (offset!==have) { req.resume(); return sendJson(res,409,{error:'offset',have}); }
          if (have===0) { const st=fs.statfsSync(config.dataDir); if (st.bavail*st.bsize<config.minFreeBytes+total) fail(507,'disk_full'); }
          const size=await appendPart(req,file,have,n);
          if (size<total) return sendJson(res,202,{have:size});
          if (await hashFile(file)!==sha) { try { fs.unlinkSync(file); } catch {} bad('hash_mismatch'); }
          return sendJson(res,install(file,total,sha)?200:201,{ok:true,have:total});
        } finally { writing.delete(file); }
      }
      if (parts[2] === 'blobs' && parts.length === 4 && validSha(parts[3]) && req.method === 'PUT') {
        const sha=parts[3];
        const uploaded=await receiveBlob(req,config.dataDir,sha,config.maxBlobBytes,config.minFreeBytes);
        return sendJson(res,install(uploaded.tmp,uploaded.size,sha)?200:201,{ok:true});
      }
      if (parts[2] === 'blobs' && parts.length === 4 && validSha(parts[3]) && req.method === 'GET') {
        const sha=parts[3], member=db.prepare('SELECT 1 FROM memberships WHERE team_id=? AND sha=?').get(teamId,sha);
        if (!member) fail(404,'not_found'); db.prepare('UPDATE memberships SET last_access=? WHERE team_id=? AND sha=?').run(now(),teamId,sha);
        const file=blobPath(config.dataDir,sha); if (!fs.existsSync(file)) fail(404,'not_found'); return serveBlob(req,res,file);
      }
      if (parts[2] === 'jobs' && parts.length === 3 && req.method === 'POST') {
        const body=await readJson(req);
        if (!validSha(body.manifest)||typeof body.appVersion!=='string'||!Array.isArray(body.segments)||!body.segments.length||body.segments.length>10000) bad('invalid_job');
        if (!db.prepare('SELECT 1 FROM memberships WHERE team_id=? AND sha=?').get(teamId,body.manifest)) bad('manifest_missing');
        const id=randomUUID(), t=now();
        transaction(db,()=>{
          db.prepare('UPDATE memberships SET last_access=? WHERE team_id=? AND sha=?').run(t,teamId,body.manifest);
          db.prepare('INSERT INTO jobs VALUES(?,?,?,?,?,?,?,NULL)').run(id,teamId,body.manifest,body.appVersion,JSON.stringify(caps(body.requires)),'queued',t);
          const ins=db.prepare("INSERT INTO segments(job_id,idx,start,end,preroll,state) VALUES(?,?,?,?,?,'pending')");
          const seen=new Set(); for(const s of body.segments){ if(!Number.isInteger(s.index)||s.index<0||seen.has(s.index)||!Number.isInteger(s.start)||!Number.isInteger(s.end)||s.start<0||s.end<=s.start||!Number.isInteger(s.preroll)||s.preroll<0) bad('invalid_segment'); seen.add(s.index); ins.run(id,s.index,s.start,s.end,s.preroll); }
        }); return sendJson(res,201,{jobId:id});
      }
      if (parts[2] === 'jobs' && parts.length === 4 && req.method === 'GET') {
        const j=db.prepare('SELECT * FROM jobs WHERE id=? AND team_id=?').get(parts[3],teamId); if(!j) fail(404,'not_found');
        const segments=db.prepare('SELECT * FROM segments WHERE job_id=? ORDER BY idx').all(j.id).map(s=>({index:s.idx,start:s.start,end:s.end,preroll:s.preroll,state:s.state,workerId:s.worker_id,progress:s.progress,attempts:s.attempts,error:s.error,result:s.result?JSON.parse(s.result):null}));
        return sendJson(res,200,{jobId:j.id,state:j.state,segments});
      }
      if (parts[2] === 'jobs' && parts.length === 5 && parts[4] === 'cancel' && req.method === 'POST') {
        const j=db.prepare('SELECT id FROM jobs WHERE id=? AND team_id=?').get(parts[3],teamId); if(!j) fail(404,'not_found');
        db.prepare("UPDATE jobs SET state='cancelled',finished=? WHERE id=?").run(now(),j.id); return sendJson(res,200,{ok:true});
      }
      if (parts[2] === 'jobs' && parts.length === 4 && req.method === 'DELETE') {
        const j=db.prepare('SELECT id FROM jobs WHERE id=? AND team_id=?').get(parts[3],teamId); if(!j) fail(404,'not_found');
        transaction(db,()=>{
          const results=db.prepare("SELECT DISTINCT json_extract(result,'$.sha') sha FROM segments WHERE job_id=? AND result IS NOT NULL").all(j.id);
          db.prepare('DELETE FROM jobs WHERE id=?').run(j.id);
          const used=db.prepare("SELECT 1 FROM jobs x LEFT JOIN segments s ON s.job_id=x.id WHERE x.team_id=? AND (x.manifest=? OR json_extract(s.result,'$.sha')=?) LIMIT 1");
          for (const r of results) if (!used.get(teamId,r.sha,r.sha)) db.prepare('DELETE FROM memberships WHERE team_id=? AND sha=? AND result=1').run(teamId,r.sha);
        });
        return sendJson(res,200,{ok:true});
      }
      if (parts[2] === 'claim' && parts.length===3 && req.method==='POST') {
        if(auth.role!=='worker') fail(403,'forbidden'); await readJson(req);
        const t=now(); const claimed=transaction(db,()=>{
          db.prepare('UPDATE workers SET last_seen=? WHERE id=?').run(t,auth.worker_id);
          db.prepare("UPDATE segments SET state='pending',worker_id=NULL,lease_id=NULL,lease_until=NULL,progress=0 WHERE state='leased' AND lease_until<=?").run(t);
          const w=db.prepare('SELECT * FROM workers WHERE id=?').get(auth.worker_id), wc=JSON.parse(w.caps);
          const rows=db.prepare("SELECT s.*,j.manifest,j.app_version,j.requires,j.state job_state FROM segments s JOIN jobs j ON j.id=s.job_id WHERE j.team_id=? AND j.app_version=? AND j.state IN ('queued','running') AND s.state='pending' ORDER BY s.idx").all(teamId,w.app_version);
          const eligible=rows.filter(s=>{const r=JSON.parse(s.requires);return (!r.dxr||wc.dxr)&&(!r.dlss||wc.dlss);});
          const peers=db.prepare('SELECT * FROM workers WHERE team_id=? AND id<>? AND last_seen>?').all(teamId,w.id,t-60000);
          const candidate=eligible.find(s=>{
            if(s.last_fail_worker!==w.id||s.last_fail_at<=t-60000)return true;
            const r=JSON.parse(s.requires);
            return !peers.some(p=>{const c=JSON.parse(p.caps);return p.app_version===w.app_version&&(!r.dxr||c.dxr)&&(!r.dlss||c.dlss);});
          });
          if(!candidate) return null;
          const leaseId=randomUUID();
          const r=db.prepare("UPDATE segments SET state='leased',worker_id=?,lease_id=?,lease_until=?,attempts=attempts+1 WHERE job_id=? AND idx=? AND state='pending'").run(w.id,leaseId,t+config.leaseMs,candidate.job_id,candidate.idx);
          if(!r.changes) fail(409,'lease_lost'); db.prepare("UPDATE jobs SET state='running' WHERE id=? AND state='queued'").run(candidate.job_id);
          return {jobId:candidate.job_id,manifest:candidate.manifest,appVersion:candidate.app_version,leaseId,segment:{index:candidate.idx,start:candidate.start,end:candidate.end,preroll:candidate.preroll}};
        });
        if(!claimed) return res.writeHead(204).end();
        return sendJson(res,200,claimed);
      }
      if (parts[2]==='jobs'&&parts.length===7&&parts[4]==='segments'&&['heartbeat','complete','fail'].includes(parts[6])&&req.method==='POST') {
        if(auth.role!=='worker') fail(403,'forbidden'); const jobId=parts[3], idx=Number(parts[5]); if(!idOk(jobId)) bad('invalid_id'); if(!Number.isInteger(idx)||idx<0) bad('invalid_segment'); const body=await readJson(req);
        const job=db.prepare('SELECT * FROM jobs WHERE id=? AND team_id=?').get(jobId,teamId); if(!job) fail(404,'not_found'); if(job.state==='cancelled') fail(409,'cancelled'); if(job.state==='done'||job.state==='failed') fail(409,'lease_lost');
        const seg=db.prepare('SELECT * FROM segments WHERE job_id=? AND idx=?').get(jobId,idx);
        if(!seg||seg.state!=='leased'||seg.lease_id!==body.leaseId||seg.worker_id!==auth.worker_id||seg.lease_until<=now()) fail(409,'lease_lost');
        const assertLease=()=>{
          const currentJob=db.prepare('SELECT state FROM jobs WHERE id=? AND team_id=?').get(jobId,teamId);
          if(currentJob?.state==='cancelled') fail(409,'cancelled');
          if(!currentJob||currentJob.state==='done'||currentJob.state==='failed') fail(409,'lease_lost');
          const current=db.prepare('SELECT * FROM segments WHERE job_id=? AND idx=?').get(jobId,idx);
          if(!current||current.state!=='leased'||current.lease_id!==body.leaseId||current.worker_id!==auth.worker_id||current.lease_until<=now()) fail(409,'lease_lost');
          return current;
        };
        const action=parts[6];
        if(action==='heartbeat') { const progress=Number(body.progress); transaction(db,()=>{const current=assertLease(); db.prepare('UPDATE segments SET progress=?,lease_until=? WHERE job_id=? AND idx=?').run(Number.isFinite(progress)?Math.max(0,Math.min(1,progress)):current.progress,now()+config.leaseMs,jobId,idx); db.prepare('UPDATE workers SET last_seen=? WHERE id=?').run(now(),auth.worker_id);}); return sendJson(res,200,{ok:true}); }
        if(action==='complete') {
          const r=body.result; if(!r||!validSha(r.sha)||!Number.isSafeInteger(r.size)||!Number.isInteger(r.frames)||!Number.isFinite(r.renderSeconds)) bad('invalid_result');
          transaction(db,()=>{
            assertLease();
            const member=db.prepare('SELECT size FROM memberships WHERE team_id=? AND sha=?').get(teamId,r.sha); if(!member||member.size!==r.size) bad('result_missing');
            db.prepare("UPDATE segments SET state='done',result=?,progress=1,lease_id=NULL,lease_until=NULL WHERE job_id=? AND idx=?").run(JSON.stringify(r),jobId,idx);
          db.prepare('UPDATE memberships SET result=1,job_id=?,last_access=? WHERE team_id=? AND sha=?').run(jobId,now(),teamId,r.sha);
          db.prepare('UPDATE workers SET last_seen=? WHERE id=?').run(now(),auth.worker_id);
            const counts=db.prepare("SELECT COUNT(*) n,SUM(state='done') d FROM segments WHERE job_id=?").get(jobId);
            if(counts.n===counts.d) db.prepare("UPDATE jobs SET state='done',finished=? WHERE id=?").run(now(),jobId);
          }); return sendJson(res,200,{ok:true});
        }
        const error=typeof body.error==='string'?body.error.slice(0,2000):'failed';
        transaction(db,()=>{
          const current=assertLease();
          if (body.release===true) {   // the worker stopped on request: not a failed attempt
            db.prepare("UPDATE segments SET state='pending',attempts=MAX(attempts-1,0),worker_id=NULL,lease_id=NULL,lease_until=NULL,progress=0 WHERE job_id=? AND idx=?").run(jobId,idx);
            db.prepare('UPDATE workers SET last_seen=? WHERE id=?').run(now(),auth.worker_id);
            return;
          }
          db.prepare("UPDATE segments SET state=?,error=?,last_fail_worker=?,last_fail_at=?,worker_id=NULL,lease_id=NULL,lease_until=NULL WHERE job_id=? AND idx=?").run(current.attempts>=3?'failed':'pending',error,auth.worker_id,now(),jobId,idx);
          db.prepare('UPDATE workers SET last_seen=? WHERE id=?').run(now(),auth.worker_id);
          if(current.attempts>=3||db.prepare("SELECT 1 FROM segments WHERE job_id=? AND state='failed'").get(jobId)) db.prepare("UPDATE jobs SET state='failed',finished=? WHERE id=?").run(now(),jobId);
        }); return sendJson(res,200,{ok:true});
      }
      return sendJson(res,404,{error:'not_found'});
    } catch (e) {
      if (!res.headersSent) sendJson(res,e.status||500,{error:e.status?e.message:'internal_error'}); else res.destroy();
    }
  };
  return run;
}
