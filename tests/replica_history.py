"""Standalone Ubuntu regression. Build test hooks only in a private source copy."""
import shutil, tempfile, subprocess
from pathlib import Path
import integration as it
from integration import SystemTests as T, ports, wait_for, Client

def build(root):
    for name in ['src','tests']:
        shutil.copytree(it.ROOT/name,root/name)
    shutil.copy(it.ROOT/'Makefile',root)
    f=root/'src/replica_storage.inc'
    s=f.read_text()
    hook=r'''
static int observe(const char *path, const Msg *snap) {
    if (!disk_save_catalog(path, snap)) return 0;
    char *file = format("%s/applied", data_dir);
    FILE *out = fopen(file,"a");
    if (!out) abort();
    fprintf(out,"%s %s\n",snap->v[10],snap->v[12]);
    fclose(out);
    free(file);
    file = format("%s/interrupt",data_dir);
    if (remove(file)==0) _exit(73);
    free(file);
    return 1;
}
'''
    import re
    s,n=re.subn(r'disk_save(?:_catalog)?\(path, &snap\)','observe(path, &snap)',s)
    assert n==1
    marker='uint64_t rev = strtoull(snap.v[10], NULL, 10);'
    assert marker in s
    f.write_text(hook+s.replace(marker,marker+'''
            char *gate = format("%s/hold",data_dir);
            int held = !access(gate,F_OK);
            free(gate);
            if (held) {
                free(path);
                return failure(E_IO,"Test gate");
            }
'''))
    subprocess.run(['make','-j4','all'],cwd=root,check=True,timeout=45)
    it.ROOT=root

def ok(r):
    assert r[0]=='OK',r

def run():
    a=T.owner
    name='history.txt'
    ok(a.command('CREATE',name))
    text='Original'
    ok(a.write(name,0,(0,text)))
    primary=next((T.data/'ss1').glob('*.doc'))
    def revision():
        with primary.open('rb') as f:
            def number():return int.from_bytes(f.read(8),'big')
            assert number()>11
            fields=[f.read(number()).decode() for i in range(12)]
            return int(fields[10])
    nodes=[T.data/n for n in ('ss2','ss3')]
    def history(node):
        return (node/'applied').read_text().splitlines()
    def requests(node):
        return (node/'storage.log').read_text().count('op=REP_STORE status=REQUEST')
    ctrl,client=ports(2)
    T.ss2=T.start_storage('ss2',T.ctrl2,T.client2)
    T.ss3=T.start_storage('ss3',ctrl,client)
    def current():return a.command('INFO',name)[1].count('(current)')==2
    wait_for(current)
    assert revision()==2
    for n in nodes:
        assert history(n)==['2 Original']
        (n/'hold').touch()
    initial=primary.read_bytes()
    base=list(map(requests,nodes))
    expected=[]
    for i in range(16):
        ok(a.write(name,0,(0,f'v{i}')))
        text=f'v{i} '+text
        assert revision()==i+3
        expected.append(f'{i+3} {text}')
        print('ACK',expected[-1])
    wait_for(lambda:all(requests(n)>b for n,b in zip(nodes,base)))
    assert all(len(history(n))==1 for n in nodes)
    print('primary responsive, both gated')
    for n in nodes:(n/'hold').unlink()
    wait_for(current,25)
    for n,b in zip(nodes,base):
        print(n.name,'applied',history(n)[1:],'requests',requests(n)-b)
    assert all(history(n)[1:]==expected for n in nodes)
    # A commit is durable at the destination but its reply never reaches NM.
    for n in nodes:(n/'hold').touch()
    ok(a.command('CREATEFOLDER','moved'))
    ok(a.command('MOVE',name,'moved'))
    name='moved/'+name
    for i in range(3):
        ok(a.write(name,0,(0,f'r{i}')))
        text=f'r{i} '+text
        expected.append(f'{19+i} {text}')
    (nodes[0]/'interrupt').touch()
    (nodes[0]/'hold').unlink()
    assert T.ss2.wait(10)==73
    assert history(nodes[0])[1:]==expected[:-2]
    T.ss2=T.start_storage('ss2',T.ctrl2,T.client2)
    wait_for(lambda:len(history(nodes[0]))==len(expected)+1)
    assert history(nodes[0])[1:]==expected
    assert history(nodes[1])[1:]==expected[:-3]
    print('lost ACK, idempotent retry, moved file and independent progress verified')
    for c in (a,T.bob,T.eve):c.close()
    for p in (T.nm,T.ss,T.ss2,T.ss3):
        p.terminate()
        p.wait(5)
    T.nm=T.start('nameserver',T.nm_port,T.data/'nm')
    wait_for(lambda:T.connectable(T.nm_port))
    T.owner=a=Client(T.nm_port,'alice')
    T.ss=T.start_storage('ss1',T.ctrl1,T.client1)
    T.ss2=T.start_storage('ss2',T.ctrl2,T.client2)
    (nodes[1]/'hold').unlink()
    T.ss3=T.start_storage('ss3',ctrl,client)
    wait_for(current,20)
    assert all(history(n)[1:]==expected for n in nodes)
    print('full restart with pending revisions, both caught up')
    # A local failure before replacing the primary must leave no new revision.
    block=Path(f'{primary}.pending.21')
    block.mkdir()
    (block/'occupied').touch()
    try:
        assert a.write(name,0,(0,'failed'))[:2]==['ERR','IO_ERROR']
        assert revision()==21
    finally:shutil.rmtree(block)
    (nodes[1]/'hold').touch()
    prior=requests(nodes[1])
    for i in range(64):
        ok(a.write(name,0,(0,f'b{i}')))
        if not i:
            wait_for(lambda:requests(nodes[1])>prior)
        text=f'b{i} '+text
        expected.append(f'{22+i} {text}')
        # Writes can outrun copying. Keep the responsive replica inside the window.
        wait_for(lambda:len(history(nodes[0]))>len(expected)-16,30)
    # A full window releases the blocked replica instead of refusing the write.
    ok(a.write(name,0,(0,'overflow')))
    text='overflow '+text
    expected.append(f'86 {text}')
    assert revision()==86
    print('persistence rollback, and a full window still accepts writes')
    # Let a transfer that was prepared before the overflow finish first.
    prior=requests(nodes[1])
    wait_for(lambda:requests(nodes[1])>prior+1)
    (nodes[1]/'hold').unlink()
    wait_for(current,35)
    resumed=expected[:-65]+expected[-1:]
    assert history(nodes[0])[1:]==expected
    assert history(nodes[1])[1:]==resumed
    assert not list(primary.parent.glob('*.pending.*'))
    ok(a.write(name,0,(0,'resumed')))
    text='resumed '+text
    expected.append(f'87 {text}')
    resumed.append(expected[-1])
    wait_for(current)
    assert history(nodes[0])[1:]==expected and history(nodes[1])[1:]==resumed
    print('responsive replica has every revision through 87, blocked one resumed from the newest')
    # Replay the original snapshot over the authenticated control channel.
    import socket
    with socket.create_connection(('127.0.0.1',T.ctrl2),timeout=5) as sock:
        fields=['CONTROL',T.server_env['DOCSPP_CLUSTER_SECRET'],'REP_STORE',primary.stem]
        import struct
        sock.sendall(struct.pack('!Q',4+int.from_bytes(initial[:8],'big'))+
                     b''.join(struct.pack('!Q',len(f))+f.encode() for f in fields)+initial[8:])
        assert it.receive(sock)[:2]==['ERR','STALE_REPLICA']
    assert history(nodes[0])[1:]==expected
    print('stale replay refused')
    T.ss.terminate()
    T.ss.wait(5)
    assert a.read(name)==text
    print('exact failover')
if __name__=='__main__':
    with tempfile.TemporaryDirectory() as temp:
        build(Path(temp))
        try:
            T.setUpClass()
            run()
        finally:T.doClassCleanups()
