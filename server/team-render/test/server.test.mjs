import test from 'node:test';
import assert from 'node:assert/strict';
import os from 'node:os';
import net from 'node:net';
import fs from 'node:fs';
import path from 'node:path';
import { createHash } from 'node:crypto';
import { createApp } from '../lib/app.js';

const sha = b => createHash('sha256').update(b).digest('hex');
async function fixture(overrides = {}, clock = { value: Date.now() }) {
  const dir=fs.mkdtempSync(path.join(os.tmpdir(),'team-render-'));
  const app=createApp({host:'127.0.0.1',port:0,dataDir:dir,trustProxy:false,quotaBytes:1e8,minFreeBytes:0,maxBlobBytes:1e7,leaseMs:200,...overrides},{now:()=>clock.value,noSweep:true});
  await new Promise(resolve=>app.server.listen(0,'127.0.0.1',resolve));
  const base=`http://127.0.0.1:${app.server.address().port}/api/team/v1`;
  async function req(route, {token,method='GET',json,body,headers={}}={}) {
    const h={...headers}; if(token)h.Authorization=`Bearer ${token}`; if(json!==undefined){h['Content-Type']='application/json';body=JSON.stringify(json);}
    const r=await fetch(base+route,{method,headers:h,body}); const data=r.status===204?null:(r.headers.get('content-type')?.includes('application/json')?await r.json():Buffer.from(await r.arrayBuffer())); return {r,data};
  }
  async function team(name='A') { const x=await req('/teams',{method:'POST',json:{name}}); assert.equal(x.r.status,201); return x.data; }
  async function join(t,worker='worker',extra={}) { const info=(await req(`/teams/${t.teamId}`,{token:t.ownerToken})).data; const x=await req('/teams/join',{method:'POST',json:{joinCode:info.joinCode,name:worker,gpu:'GPU',appVersion:'1.0',caps:{dxr:true,dlss:true},...extra}}); return x; }
  return {app,base,req,team,join,clock,dir,close:async()=>{await new Promise(resolve=>app.server.close(resolve));app.close();fs.rmSync(dir,{recursive:true,force:true});}};
}

test('teams, auth, blob membership, streaming get and ranges', async t=>{
  const f=await fixture(); t.after(f.close);
  const a=await f.team();
  assert.equal((await f.req('/teams/join',{method:'POST',json:{joinCode:'BAD-CODE',name:'w',gpu:'g',appVersion:'1',caps:{}}})).r.status,400);
  const w=await f.join(a); assert.equal(w.r.status,201);
  const b=await f.team('B');
  assert.equal((await f.req(`/teams/${a.teamId}/jobs`,{method:'POST',token:w.data.workerToken,json:{}})).r.status,403);
  assert.equal((await f.req(`/teams/${b.teamId}`,{token:a.ownerToken})).r.status,403);
  assert.equal((await f.req(`/teams/${a.teamId}`,{token:'wrong'})).r.status,401);
  const content=Buffer.from('blob body for team A'), hash=sha(content);
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/missing`,{method:'POST',token:a.ownerToken,json:{hashes:[hash]}})).data,{missing:[hash]});
  assert.equal((await f.req(`/teams/${a.teamId}/blobs/${hash}`,{method:'PUT',token:a.ownerToken,body:content,headers:{'Content-Length':String(content.length)}})).r.status,201);
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/missing`,{method:'POST',token:w.data.workerToken,json:{hashes:[hash]}})).data,{missing:[]});
  const full=await f.req(`/teams/${a.teamId}/blobs/${hash}`,{token:w.data.workerToken}); assert.equal(full.r.status,200); assert.deepEqual(full.data,content);
  const range=await f.req(`/teams/${a.teamId}/blobs/${hash}`,{token:a.ownerToken,headers:{Range:'bytes=5-8'}}); assert.equal(range.r.status,206); assert.equal(range.r.headers.get('content-range'),`bytes 5-8/${content.length}`); assert.deepEqual(range.data,content.subarray(5,9));
  assert.equal((await f.req(`/teams/${a.teamId}/blobs/${hash}`,{token:a.ownerToken,headers:{Range:'bytes=999-'}})).r.status,416);
  assert.equal((await f.req(`/teams/${b.teamId}/blobs/${hash}`,{token:b.ownerToken})).r.status,404);
  assert.deepEqual((await f.req(`/teams/${b.teamId}/blobs/missing`,{method:'POST',token:b.ownerToken,json:{hashes:[hash]}})).data,{missing:[hash]});
  assert.equal((await f.req(`/teams/${a.teamId}/blobs/${hash}`,{method:'PUT',token:a.ownerToken,body:Buffer.from('wrong'),headers:{'Content-Length':'5'}})).r.status,400);
  const emptyHash=sha(Buffer.alloc(0));
  assert.equal((await f.req(`/teams/${a.teamId}/blobs/${emptyHash}`,{method:'PUT',token:a.ownerToken,body:Buffer.alloc(0),headers:{'Content-Length':'0'}})).r.status,201);
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/missing`,{method:'POST',token:a.ownerToken,json:{hashes:[emptyHash]}})).data,{missing:[]});
  const empty=await f.req(`/teams/${a.teamId}/blobs/${emptyHash}`,{token:a.ownerToken}); assert.equal(empty.r.status,200); assert.equal(empty.data.length,0);
});

test('jobs lease atomically, renew, expire, complete, fail and cancel', async t=>{
  const f=await fixture({leaseMs:90}); t.after(f.close);
  const team=await f.team(), worker=(await f.join(team)).data;
  const manifest=Buffer.from('{"format":1}'), m=sha(manifest);
  const jobPost=(manifestHash,segments=[{index:0,start:0,end:5,preroll:0},{index:1,start:5,end:10,preroll:0}])=>f.req(`/teams/${team.teamId}/jobs`,{method:'POST',token:team.ownerToken,json:{manifest:manifestHash,appVersion:'1.0',requires:{dxr:false},segments}});
  assert.equal((await jobPost(m)).r.status,400);
  await f.req(`/teams/${team.teamId}/blobs/${m}`,{method:'PUT',token:team.ownerToken,body:manifest,headers:{'Content-Length':String(manifest.length)}});
  const j=(await jobPost(m)).data.jobId;
  const claims=await Promise.all([f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}}),f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}})]);
  assert.ok(claims.every(x=>x.r.status===200)); assert.notEqual(claims[0].data.segment.index,claims[1].data.segment.index);
  const lease=claims[0].data;
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${j}/segments/${lease.segment.index}/heartbeat`,{method:'POST',token:worker.workerToken,json:{leaseId:lease.leaseId,progress:.5}})).r.status,200);
  await new Promise(r=>setTimeout(r,50));
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${j}/segments/${lease.segment.index}/heartbeat`,{method:'POST',token:worker.workerToken,json:{leaseId:lease.leaseId,progress:.6}})).r.status,200);
  const other=(await f.team('other')).teamId;
  assert.ok(other);
  // Finish the second segment by uploading a result first.
  const second=claims[1].data, bytes=Buffer.from('segment result'), resultSha=sha(bytes);
  await f.req(`/teams/${team.teamId}/blobs/${resultSha}`,{method:'PUT',token:worker.workerToken,body:bytes,headers:{'Content-Length':String(bytes.length)}});
  const result={sha:resultSha,size:bytes.length,frames:5,renderSeconds:1};
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${j}/segments/${second.segment.index}/complete`,{method:'POST',token:worker.workerToken,json:{leaseId:second.leaseId,result}})).r.status,200);
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${j}/segments/${lease.segment.index}/complete`,{method:'POST',token:worker.workerToken,json:{leaseId:lease.leaseId,result}})).r.status,200);
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${j}`,{token:team.ownerToken})).data.state,'done');
  const expiryJob=(await jobPost(m,[{index:0,start:0,end:1,preroll:0}])).data.jobId;
  const before=(await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}})).data;
  assert.equal(before.jobId,expiryJob); f.clock.value+=100;
  const after=(await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}})).data;
  assert.equal(after.jobId,expiryJob); assert.notEqual(after.leaseId,before.leaseId);
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${expiryJob}/segments/0/complete`,{method:'POST',token:worker.workerToken,json:{leaseId:after.leaseId,result}})).r.status,200);
  const failJob=(await jobPost(m,[{index:0,start:0,end:1,preroll:0}])).data.jobId;
  for(let n=0;n<3;n++){ const c=(await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}})).data; assert.equal(c.jobId,failJob); assert.equal((await f.req(`/teams/${team.teamId}/jobs/${failJob}/segments/0/fail`,{method:'POST',token:worker.workerToken,json:{leaseId:c.leaseId,error:'oops'}})).r.status,200); }
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${failJob}`,{token:team.ownerToken})).data.state,'failed');
  const cancelJob=(await jobPost(m,[{index:0,start:0,end:1,preroll:0}])).data.jobId;
  const c=(await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:worker.workerToken,json:{}})).data;
  await f.req(`/teams/${team.teamId}/jobs/${cancelJob}/cancel`,{method:'POST',token:team.ownerToken,json:{}});
  assert.equal((await f.req(`/teams/${team.teamId}/jobs/${cancelJob}/segments/0/heartbeat`,{method:'POST',token:worker.workerToken,json:{leaseId:c.leaseId}})).data.error,'cancelled');
});

test('capability/version filtering, quota and injected-clock sweep', async t=>{
  const clock={value:1_800_000_000_000}, f=await fixture({quotaBytes:4,leaseMs:30},clock); t.after(f.close);
  const team=await f.team(), w=(await f.join(team,'weak',{caps:{dxr:false,dlss:false}})).data;
  const bytes=Buffer.from('12345'), h=sha(bytes);
  assert.equal((await f.req(`/teams/${team.teamId}/blobs/${h}`,{method:'PUT',token:team.ownerToken,body:bytes,headers:{'Content-Length':String(bytes.length)}})).data.error,'quota');
  const one=Buffer.from('x'), oneHash=sha(one);
  await f.req(`/teams/${team.teamId}/blobs/${oneHash}`,{method:'PUT',token:team.ownerToken,body:one,headers:{'Content-Length':'1'}});
  const job=(await f.req(`/teams/${team.teamId}/jobs`,{method:'POST',token:team.ownerToken,json:{manifest:oneHash,appVersion:'other',requires:{dxr:true},segments:[{index:0,start:0,end:1,preroll:0}]}})).data.jobId;
  assert.equal((await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:w.workerToken,json:{}})).r.status,204);
  const capJob=(await f.req(`/teams/${team.teamId}/jobs`,{method:'POST',token:team.ownerToken,json:{manifest:oneHash,appVersion:'1.0',requires:{dxr:true},segments:[{index:0,start:0,end:1,preroll:0}]}})).data.jobId;
  assert.equal((await f.req(`/teams/${team.teamId}/claim`,{method:'POST',token:w.workerToken,json:{}})).r.status,204);
  clock.value+=31*86400000; f.app.sweep();
  assert.equal((await f.req(`/teams/${team.teamId}/blobs/${oneHash}`,{token:team.ownerToken})).r.status,404);
  assert.ok(job&&capJob);
});

test('resumable blob parts: append in order, resume after a lost answer, verify the hash', async t=>{
  const f=await fixture(); t.after(f.close);
  const a=await f.team();
  const content=Buffer.alloc(300000,7); content.write('parts',100); const hash=sha(content), total=content.length;
  const put=(offset,len)=>f.req(`/teams/${a.teamId}/blobs/${hash}/parts?offset=${offset}&total=${total}`,{method:'PUT',token:a.ownerToken,body:content.subarray(offset,offset+len),headers:{'Content-Length':String(len)}});
  let x=await put(0,100000); assert.equal(x.r.status,202); assert.equal(x.data.have,100000);
  x=await put(0,100000); assert.equal(x.r.status,409); assert.equal(x.data.have,100000);   // the answer was lost: resume
  x=await put(100000,150000); assert.equal(x.r.status,202);
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/missing`,{method:'POST',token:a.ownerToken,json:{hashes:[hash]}})).data,{missing:[hash]});
  x=await put(250000,50000); assert.equal(x.r.status,201);
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/missing`,{method:'POST',token:a.ownerToken,json:{hashes:[hash]}})).data,{missing:[]});
  assert.deepEqual((await f.req(`/teams/${a.teamId}/blobs/${hash}`,{token:a.ownerToken})).data,content);
  const wrong=Buffer.alloc(10,1), wrongHash=sha(Buffer.alloc(10,2));
  x=await f.req(`/teams/${a.teamId}/blobs/${wrongHash}/parts?offset=0&total=10`,{method:'PUT',token:a.ownerToken,body:wrong,headers:{'Content-Length':'10'}});
  assert.equal(x.r.status,400);
  x=await f.req(`/teams/${a.teamId}/blobs/${hash}/parts?offset=0&total=${2e7}`,{method:'PUT',token:a.ownerToken,body:wrong,headers:{'Content-Length':'10'}});
  assert.equal(x.r.status,413);
});

test('bad URLs, foreign worker removal, shared result blobs, release and finished uploads', async t=>{
  const f=await fixture({leaseMs:5000}); t.after(f.close);
  const a=await f.team('A'), b=await f.team('B'), wa=(await f.join(a)).data, wb=(await f.join(b)).data;
  const port=new URL(f.base).port;
  const status=await new Promise((resolve,reject)=>{ const s=net.connect(Number(port),'127.0.0.1',()=>s.write('GET //[ HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n')); let d=''; s.on('data',c=>d+=c); s.on('end',()=>resolve(d.split(' ')[1])); s.on('error',reject); });
  assert.equal(status,'400');
  assert.equal((await f.req('/health')).r.status,200);
  assert.equal((await f.req(`/teams/${a.teamId}/workers/${wb.workerId}`,{method:'DELETE',token:a.ownerToken})).r.status,404);
  assert.equal((await f.req(`/teams/${b.teamId}/claim`,{method:'POST',token:wb.workerToken,json:{}})).r.status,204);
  const put=(bytes,token)=>f.req(`/teams/${a.teamId}/blobs/${sha(bytes)}`,{method:'PUT',token,body:bytes,headers:{'Content-Length':String(bytes.length)}});
  const manifest=Buffer.from('{"format":1,"x":2}'); await put(manifest,a.ownerToken);
  const job=async()=>(await f.req(`/teams/${a.teamId}/jobs`,{method:'POST',token:a.ownerToken,json:{manifest:sha(manifest),appVersion:'1.0',requires:{},segments:[{index:0,start:0,end:1,preroll:0}]}})).data.jobId;
  const claim=async()=>(await f.req(`/teams/${a.teamId}/claim`,{method:'POST',token:wa.workerToken,json:{}})).data;
  const act=(c,action,body)=>f.req(`/teams/${a.teamId}/jobs/${c.jobId}/segments/0/${action}`,{method:'POST',token:wa.workerToken,json:{leaseId:c.leaseId,...body}});
  const j1=await job(), j2=await job();
  for(let n=0;n<4;n++){ const c=await claim(); assert.equal((await act(c,'fail',{release:true,error:'left'})).r.status,200); }
  const out=Buffer.from('same result'); await put(out,wa.workerToken);
  const result={sha:sha(out),size:out.length,frames:1,renderSeconds:1};
  for(let n=0;n<2;n++) assert.equal((await act(await claim(),'complete',{result})).r.status,200);
  const get=()=>f.req(`/teams/${a.teamId}/blobs/${sha(out)}`,{token:a.ownerToken});
  await f.req(`/teams/${a.teamId}/jobs/${j2}`,{method:'DELETE',token:a.ownerToken});
  assert.equal((await get()).r.status,200);
  const late=await f.req(`/teams/${a.teamId}/blobs/${sha(out)}/parts?offset=0&total=${out.length}`,{method:'PUT',token:a.ownerToken,body:out,headers:{'Content-Length':String(out.length)}});
  assert.equal(late.r.status,200);
  await f.req(`/teams/${a.teamId}/jobs/${j1}`,{method:'DELETE',token:a.ownerToken});
  assert.equal((await get()).r.status,404);
});
