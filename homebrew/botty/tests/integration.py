#!/usr/bin/env python3
"""Exercise the real native HTTP service + UnRAR with a local rTorrent SCGI fixture."""
import json,pathlib,shutil,socket,subprocess,tempfile,time,urllib.request,urllib.error,threading,concurrent.futures
from rtorrent_fixture import RtorrentFixture
from shadow_fixture import ShadowFixture
from make_fixtures import build, single
ROOT=pathlib.Path(__file__).resolve().parents[1]
PASS='B7mQ2x'

def free_port():
    with socket.socket() as s:s.bind(('127.0.0.1',0));return s.getsockname()[1]

with tempfile.TemporaryDirectory(prefix='botty-integration-') as directory:
    root=pathlib.Path(directory);fixtures=build(root/'fixtures')
    complete=root/'downloads/complete';complete.mkdir(parents=True)
    shutil.copy(fixtures/'app.rar',complete/'app.rar');shutil.copy(fixtures/'bad-crc.rar',complete/'bad.rar')
    single(complete/'cancel.rar',[('large.bin',b'cancel test data '*4194304)])
    config=root/'rtorrent/state';config.mkdir(parents=True)
    (config/'botty-credentials.json').write_text(json.dumps(dict(username='botty',password=PASS)))
    entries=[]
    for i,name in enumerate(['app.rar','bad.rar','cancel.rar'],1):
        size=(complete/name).stat().st_size
        entries.append(dict(id=i,hashString=str(i)*40,name=name,status=6,percentDone=1,leftUntilDone=0,totalSize=size,downloadDir=str(complete),rateDownload=0,rateUpload=0,error=0,errorString='',files=[dict(name=name,length=size,bytesCompleted=size)]))
    entries[0].update(peersConnected=12,peersSendingToUs=7,peersGettingFromUs=3)
    entries[1].update(peersConnected=0,peersSendingToUs=0,peersGettingFromUs=0)
    refuse_stop=False
    sabotage_stop=False
    def rpc_hook(method, params):
        if method in ('d.stop', 'd.erase'):
            t=next(t for t in entries if t['hashString']==params[0])
            if method=='d.stop':
                if not refuse_stop:t['status']=0
                if sabotage_stop:(complete/(t['files'][0]['name']+'.part')).mkdir()
                return 0
            # The engine only erases its record; Botty must delete exact files first.
            assert t['status']==0
            for file in t['files']:
                for suffix in ['', '.part']:assert not (complete/(file['name']+suffix)).exists()
        return NotImplemented
    rpc=RtorrentFixture(entries,rpc_hook)
    shadow=ShadowFixture(online=False)
    port=free_port();origin=f'http://127.0.0.1:{port}';process=None;token=''
    def request(path,body=None,headers=None,expected=200,auth=True):
        h={'Content-Type':'application/json'}
        if auth:h['X-Botty-Token']=token
        h.update(headers or {})
        req=urllib.request.Request(origin+path,data=None if body is None else json.dumps(body).encode(),headers=h)
        try:r=urllib.request.urlopen(req,timeout=10)
        except urllib.error.HTTPError as e:r=e
        data=r.read();assert r.status==expected,(path,r.status,data)
        return json.loads(data) if 'application/json' in r.headers.get('Content-Type','') else data.decode()
    def start():
        global process,token
        process=subprocess.Popen([str(ROOT/'build/botty-native'),'--root',str(root),'--ui',str(ROOT/'ui'),'--port',str(port),'--rpc-port',str(rpc.server_port),'--shadow-port',str(shadow.port)],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        for _ in range(100):
            if process.poll() is not None:raise RuntimeError(process.stderr.read().decode())
            try:
                token=request('/api/bootstrap',auth=False)['token'];return
            except (ConnectionError,urllib.error.URLError):time.sleep(.05)
        raise AssertionError('Service did not start')
    def stop():
        process.terminate();process.wait(timeout=5)
    def wait_job(job_id):
        for _ in range(100):
            state=request('/api/state')
            job=next(j for j in state['jobs'] if j['id']==job_id)
            if not state['extracting'] and job['status']!='extracting':return job
            time.sleep(.05)
        raise AssertionError('Extraction did not finish')
    try:
        start()
        assert request('/health')['app']=='Botty'
        assert request('/health')['apiVersion']==1
        assert set(request('/health'))=={'app','version','titleId','apiVersion'} # Installed native clients reject nested fields.
        request('/api/rest-mode',auth=False,expected=403)
        assert request('/api/rest-mode')['active'] is False
        assert request('/api/rest-mode')['status']=='unsupported'
        assert 'password' not in request('/health')
        assert 'password' not in request('/api/bootstrap')
        request('/api/connections',auth=False,expected=403)
        request('/api/connections',headers={'Host':'untrusted.example'},expected=403)
        request('/api/connections',headers={'Origin':'https://untrusted.example'},expected=403)
        details=request('/api/connections')
        assert details['username']=='botty' and details['password']==PASS
        assert details['apiVersion']==1
        assert not details['url'] or details['url'].startswith('http://192.168.')
        PASS='1234567890abcdef1234567890abcdef'
        (config/'botty-credentials.json').write_text(json.dumps(dict(username='botty',password=PASS)))
        assert request('/api/connections')['password']==PASS
        PASS='B7mQ2x'
        (config/'botty-credentials.json').write_text(json.dumps(dict(username='botty',password=PASS)))
        assert '<title>Botty Downloads</title>' in request('/')
        request('/api/state',auth=False,expected=403)
        request('/api/state',headers={'Origin':'https://untrusted.example'},expected=403)
        request('/api/state',headers={'Host':'untrusted.example'},expected=403)
        request('/fs/etc/passwd',expected=404)
        state=request('/api/state');assert len(state['torrents'])==3 and state['transmissionReady']
        assert state['torrentEngine']=='rtorrent'
        assert state['restMode']['status']=='unsupported'
        assert state['torrents'][0]['peersConnected']==12
        assert state['torrents'][0]['peersSendingToUs']==7 and state['torrents'][0]['peersGettingFromUs']==3
        assert state['torrents'][1]['peersConnected']==0
        assert state['torrents'][0]['eta']==-1
        entries[0].update(leftUntilDone=1200,rateDownload=10,status=4)
        observed_at=time.monotonic()
        assert request('/api/state')['torrents'][0]['eta']==-1
        time.sleep(5.1)
        entries[0].update(leftUntilDone=1149,rateDownload=100000)
        eta=request('/api/state')['torrents'][0]['eta']
        expected_eta=1149*(time.monotonic()-observed_at)/51
        assert abs(eta-expected_eta)<10,(eta,expected_eta)
        request('/api/torrent',{'action':'pause','id':1})
        assert request('/api/state')['torrents'][0]['eta']==-1
        request('/api/torrent',{'action':'resume','id':1})
        assert request('/api/state')['torrents'][0]['eta']==-1
        entries[0].update(leftUntilDone=0,rateDownload=0,status=6)
        request('/api/torrent',{'action':'remove','id':1},expected=400)
        request('/api/torrent',{'action':'add','magnet':'http://unexpected.example'},expected=400)
        request('/api/torrent',{'action':'pause','id':1})
        entries[0]['status']=2
        request('/api/extract',{'id':1,'archive':'app.rar'},expected=400)
        entries[0]['status']=6
        entries[0]['files'][0]['bytesCompleted']-=1
        request('/api/extract',{'id':1,'archive':'app.rar'},expected=400)
        entries[0]['files'][0]['bytesCompleted']+=1
        request('/api/extract',{'id':1,'archive':'../app.rar'},expected=400)
        job=request('/api/extract',{'id':1,'archive':'app.rar'},expected=202)
        ready=wait_job(job['id']);assert ready['status']=='ready',ready
        request('/api/cancel-extraction',{'id':job['id']},expected=400)
        request('/api/dismiss-extraction',{'id':job['id']},auth=False,expected=403)
        request('/api/dismiss-extraction',{'id':job['id']})
        assert next(j for j in request('/api/state')['jobs'] if j['id']==job['id'])['dismissed']
        assert (root/'extracted'/job['id']/'Demo/eboot.bin').exists()
        moved=request('/api/move',{'id':job['id']});assert moved['status']=='moved'
        assert (root/'test-library/PPSA12345-app/eboot.bin').read_bytes()==b'original test bytes'*400
        assert (complete/'app.rar').exists()
        request('/api/delete-extraction',{'id':job['id']},expected=400)
        request('/api/extract',{'id':1,'archive':'app.rar'},expected=400)
        bad=request('/api/extract',{'id':2,'archive':'bad.rar'},expected=202)
        assert wait_job(bad['id'])['status']=='failed'
        request('/api/move',{'id':bad['id']},expected=400)
        request('/api/dismiss-extraction',{'id':bad['id']})
        assert not (root/'extracted'/(bad['id']+'.working')).exists()
        request('/api/delete-extraction',{'id':bad['id']})
        assert (complete/'bad.rar').exists()
        cancel=request('/api/extract',{'id':3,'archive':'cancel.rar'},expected=202)
        request('/api/dismiss-extraction',{'id':cancel['id']},expected=400)
        request('/api/cancel-extraction',{'id':cancel['id']},auth=False,expected=403)
        request('/api/torrent',{'action':'remove-data','id':3,'confirmed':True},expected=400)
        request('/api/cancel-extraction',{'id':cancel['id']},expected=202)
        stopped=wait_job(cancel['id']);assert stopped['status']=='cancelled',stopped
        request('/api/dismiss-extraction',{'id':cancel['id']})
        assert not (root/'extracted'/(cancel['id']+'.working')).exists()
        assert (complete/'cancel.rar').exists()
        stop()
        interrupted='a'*32
        (root/'jobs'/f'{interrupted}.json').write_text(json.dumps(dict(id=interrupted,status='extracting',name='Interrupted test')))
        partial=root/'extracted'/(interrupted+'.working');partial.mkdir();(partial/'partial.bin').write_bytes(b'partial')
        resume_id='b'*32
        shutil.copy(fixtures/'app.rar',complete/'resume.rar')
        resume_size=(complete/'resume.rar').stat().st_size
        entries.append(dict(entries[0],id=4,hashString='4'*40,name='resume.rar',files=[dict(name='resume.rar',length=resume_size,bytesCompleted=resume_size)]))
        stage=root/'extracted'/(resume_id+'.working');(stage/'Demo/sce_sys').mkdir(parents=True)
        (stage/'Demo/sce_sys/param.json').write_text(json.dumps({'titleId':'PPSA12345'}))
        (stage/'Demo/eboot.bin').write_bytes(b'incomplete')
        kept_time=(stage/'Demo/sce_sys/param.json').stat().st_mtime_ns
        (root/'jobs'/f'{resume_id}.json').write_text(json.dumps(dict(id=resume_id,status='extracting',name='Resume test',hash='4'*40,archive='resume.rar')))
        start()
        restored=next(j for j in request('/api/state')['jobs'] if j['id']==interrupted)
        assert restored['status']=='interrupted'
        request('/api/dismiss-extraction',{'id':interrupted});assert not partial.exists()
        assert (root/'test-library/PPSA12345-app/eboot.bin').exists()
        resumed=request('/api/extract',{'id':4,'archive':'resume.rar'},expected=202)
        assert resumed['id']==resume_id
        assert wait_job(resume_id)['status']=='ready'
        assert (root/'extracted'/resume_id/'Demo/sce_sys/param.json').stat().st_mtime_ns==kept_time
        assert (root/'extracted'/resume_id/'Demo/eboot.bin').read_bytes()==b'original test bytes'*400
        assert len([j for j in request('/api/state')['jobs'] if j['id']==resume_id])==1
        assert request('/api/state')['torrentRemovalSupported']
        request('/api/torrent',{'action':'remove-data','id':1},expected=400)
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},auth=False,expected=403)
        original=entries[0]['downloadDir'];entries[0]['downloadDir']=str(root/'test-library')
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        entries[0]['downloadDir']=original
        original_name=entries[0]['files'][0]['name'];entries[0]['files'][0]['name']='../outside.rar'
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        entries[0]['files'][0]['name']='linked/eboot.bin';(complete/'linked').symlink_to(root/'test-library/PPSA12345-app')
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        (complete/'linked').unlink();entries[0]['files'][0]['name']=original_name
        other_name=entries[1]['files'][0]['name'];entries[1]['files'][0]['name']=original_name
        alias=root/'download-alias';alias.symlink_to(complete,target_is_directory=True)
        other_directory=entries[1]['downloadDir'];entries[1]['downloadDir']=str(alias)
        snapshot=request('/api/state')['torrents']
        assert snapshot[0]['files'][0]['name']==snapshot[1]['files'][0]['name'],snapshot
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        assert (complete/'app.rar').exists()
        entries[1]['files'][0]['name']=other_name
        entries[1]['downloadDir']=other_directory;alias.unlink()
        refuse_stop=True;entries[0]['status']=6
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        assert (complete/'app.rar').exists() and any(t['id']==1 for t in entries)
        refuse_stop=False;sabotage_stop=True
        request('/api/torrent',{'action':'remove-data','id':1,'confirmed':True},expected=400)
        assert (complete/'app.rar').exists() and any(t['id']==1 and t['status']==0 for t in entries)
        sabotage_stop=False;(complete/'app.rar.part').rmdir()
        (complete/'app.rar.part').write_bytes(b'partial download')
        (complete/'unrelated.txt').write_text('keep')
        task=root/'automatic'/('1'*40+'.json');task.write_text(json.dumps({'hash':'1'*40,'status':'tracked'}))
        entered,release=threading.Event(),threading.Event()
        def block_stop(method,params):
            if method=='d.stop':
                entered.set()
                assert release.wait(4), 'Progress endpoint was blocked by deletion'
            return NotImplemented
        rpc.hook=block_stop
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
            pending=executor.submit(request,'/api/torrent',{'action':'remove-data','id':1,'confirmed':True})
            try:
                assert entered.wait(3)
                live=request('/api/processing')['tasks'][0]
                assert live['status']=='running' and live['id']=='1' and live['eta']==-1
            finally:
                release.set()
            pending.result(timeout=5)
        rpc.hook=None
        assert not (complete/'app.rar').exists() and (complete/'bad.rar').exists()
        assert not (complete/'app.rar.part').exists() and (complete/'unrelated.txt').read_text()=='keep'
        assert (root/'test-library/PPSA12345-app/eboot.bin').read_bytes()==b'original test bytes'*400
        assert json.loads(task.read_text())['status']=='deletion-requested'
        assert all(t['id']!=1 for t in request('/api/state')['torrents'])
        assert any(j['status']=='moved' for j in request('/api/state')['jobs'])
        assert request('/api/state')['libraryDeletionSupported']
        request('/api/delete-library-game',{'id':job['id'],'confirmed':True},auth=False,expected=403)
        request('/api/delete-library-game',{'id':job['id']},expected=400)
        assert (root/'test-library/PPSA12345-app/eboot.bin').exists()
        request('/api/delete-library-game',{'id':job['id'],'confirmed':True},expected=202)
        for _ in range(100):
            if request('/api/processing')['tasks'][0]['status']=='completed':break
            time.sleep(.05)
        task_state=request('/api/processing')['tasks'][0]
        assert task_state['status']=='completed' and task_state['bytes']==task_state['total'] and task_state['total']>0
        request('/api/processing',auth=False,expected=403)
        assert not (root/'test-library/PPSA12345-app').exists()
        assert (complete/'bad.rar').exists() and (complete/'resume.rar').exists()
        assert not any(j['id']==job['id'] for j in request('/api/state')['jobs'])
        # A completed local image is prepared without archive UI or a second move request.
        image = complete/'PPSA54321.exfat'; image.write_bytes(b'xxxEXFAT   '+bytes(512))
        entries.append(dict(id=9,hashString='9'*40,name='PS5 image',status=6,percentDone=1,leftUntilDone=0,totalSize=image.stat().st_size,downloadDir=str(complete),error=0,errorString='',files=[dict(name=image.name,length=image.stat().st_size,bytesCompleted=image.stat().st_size)]))
        image_torrent=next(t for t in request('/api/state')['torrents'] if t['hashString']=='9'*40)
        assert image_torrent['looseContent']
        prepared=request('/api/extract',{'id':image_torrent['id'],'archive':'','automatic':True},expected=202)
        prepared=wait_job(prepared['id']);assert prepared['status']=='moved',prepared
        assert prepared['libraryStatus']=='pending' and 'home screen' in prepared['phase']
        assert image.read_bytes()==(root/'test-library'/image.name).read_bytes()
        # A retained adopted import remains resumable, but cannot be discarded
        # as an extraction copy before Library, including an old pre-publication
        # move-error journal recovered while the output disk is unavailable.
        retained_id='fe'*16; retained=root/'extracted'/retained_id
        retained.mkdir(); retained_image=retained/'PPSA77777.exfat'; retained_image.write_bytes(image.read_bytes())
        (root/'jobs'/(retained_id+'.json')).write_text(json.dumps(dict(id=retained_id,name='Recovered import',status='move-error',storage='internal',remote=True,adoptedImport=True,automatic=False)))
        offline_retained=root/'offline-retained'; retained.rename(offline_retained)
        stop(); start()
        recovered=next(j for j in request('/api/state')['jobs'] if j['id']==retained_id)
        assert recovered['status']=='ready' and recovered['adoptedImport']
        offline_retained.rename(retained) # Simulate the disk/output becoming available again.
        request('/api/delete-extraction',{'id':retained_id},expected=400)
        request('/api/dismiss-extraction',{'id':retained_id},expected=400)
        assert retained_image.exists()
        assert request('/api/move',{'id':retained_id})['status']=='moved'
        assert (root/'test-library/PPSA77777.exfat').read_bytes()==image.read_bytes()
        # A known package cannot use local conversion, including an encoded magnet display name.
        hash_='ab'*20
        magnet='magnet:?xt=urn:btih:'+hash_+'&dn=Game%2E%46%50%4b%47'
        rejected=request('/api/torrent',{'action':'add','magnet':magnet,'automatic':True},expected=400)
        assert 'Server' in rejected['error'] and not (root/'automatic'/(hash_+'.json')).exists()
        assert not any(c['method']=='load.start' and c['params'][1]==magnet for c in rpc.calls)
        added=request('/api/torrent',{'action':'add','magnet':magnet,'automatic':True,'keepPackages':True})['torrent-added']
        (complete/'game.pkg').write_bytes(b'pkg')
        archive=(fixtures/'app.rar').read_bytes()
        (complete/'mixed.rar').write_bytes(archive)
        entries.append(dict(id=10,hashString=hash_,name='Unknown PS5 release',status=0,leftUntilDone=0,totalSize=3+len(archive),downloadDir=str(complete),error=0,files=[dict(name='game.pkg',length=3,bytesCompleted=3),dict(name='mixed.rar',length=len(archive),bytesCompleted=len(archive))]))
        request('/api/torrent',{'id':added['id'],'action':'resume'})
        task_path=root/'automatic'/(hash_+'.json')
        for _ in range(300):
            if json.loads(task_path.read_text())['status']=='download-only': break
            time.sleep(.05)
        assert json.loads(task_path.read_text())['status']=='download-only'
        state=request('/api/state')
        package=next(t for t in state['torrents'] if t['hashString']==hash_)
        assert package['status']==6 and package['error']==0 and (complete/'game.pkg').read_bytes()==b'pkg'
        assert (complete/'mixed.rar').read_bytes()==archive
        assert not any(j.get('torrentId')==added['id'] for j in state['jobs'])
        request('/api/extract',{'id':added['id']},expected=400)

        # rTorrent can discover package members after accepting a magnet with no format hint.
        for late_hash, mode in [('cd'*20, {'automatic':True,'keepPackages':True}), ('ef'*20, {'automatic':False})]:
            magnet='magnet:?xt=urn:btih:'+late_hash
            late_id=request('/api/torrent',{'action':'add','magnet':magnet,'automatic':True})['torrent-added']['id']
            member=late_hash[:2]+'.fpkg'
            partial=complete/member
            partial.write_bytes(b'pa')
            entries.append(dict(id=late_id,hashString=late_hash,name='Untitled',status=4,leftUntilDone=3,totalSize=5,downloadDir=str(complete),files=[dict(name=member,length=5,bytesCompleted=2)]))
            for _ in range(300):
                late=next(t for t in request('/api/state')['torrents'] if t['id']==late_id)
                if late['status']==0: break
                time.sleep(.05)
            assert late['status']==0 and late['leftUntilDone']==3 and 'Server' in late['errorString']
            request('/api/torrent',{'id':late_id,'action':'resume'},expected=400)
            assert request('/api/torrent',{'action':'add','magnet':magnet,**mode})['torrent-duplicate']['id']==late_id
            task=json.loads((root/'automatic'/(late_hash+'.json')).read_text())
            expected_status='waiting' if mode['automatic'] else 'download-only'
            assert task['status']==expected_status and task['keepPackages']==mode.get('keepPackages',False)
            late=next(t for t in request('/api/state')['torrents'] if t['id']==late_id)
            assert late['status']==0 and late['error']==0 and partial.read_bytes()==b'pa'
            request('/api/torrent',{'id':late_id,'action':'resume'})
            late=next(t for t in request('/api/state')['torrents'] if t['id']==late_id)
            assert late['status']==4 and late['leftUntilDone']==3
            assert sum(c['method']=='load.start' and c['params'][1]==magnet for c in rpc.calls)==1

        rpc.assert_clean()
        assert request('/api/beta/shutdown',{'confirmed':True})['ok'] is True
        assert process.wait(timeout=15)==0
        assert (complete/'bad.rar').exists() and (complete/'resume.rar').exists()
        print('HTTP integration passed: local access controls, rTorrent SCGI framing and RPC, download completeness, real extraction/CRC, library moves, source preservation, cleanup and crash recovery.')
    finally:
        if process and process.poll() is None:stop()
        rpc.shutdown();rpc.server_close();shadow.close()
