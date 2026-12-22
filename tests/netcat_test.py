#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Production stream relay: binary duplex, EOF/FIN, timeouts and argument errors."""
from pathlib import Path
import socket,subprocess,threading,sys,time
binary=str(Path(sys.argv[1]).resolve())
payload=bytes(range(256))*8192
reply=bytes(reversed(range(256)))*2048
for early_fin in (False,True):
    listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1)
    received=[]
    def server():
        connection,_=listener.accept()
        with connection:
            connection.sendall(reply)
            if early_fin:connection.shutdown(socket.SHUT_WR)
            data=bytearray()
            while block:=connection.recv(997):data.extend(block)
            received.append(bytes(data))
        listener.close()
    thread=threading.Thread(target=server);thread.start()
    result=subprocess.run([binary,'-w','5','127.0.0.1',str(listener.getsockname()[1])],input=payload,capture_output=True,timeout=10)
    thread.join(5)
    assert not thread.is_alive() and result.returncode==0,result.stderr
    assert received==[payload] and result.stdout==reply
# A peer that never finishes must not keep a log-upload command indefinitely.
listener=socket.socket();listener.bind(('127.0.0.1',0));listener.listen(1)
def stall():
    connection,_=listener.accept()
    with connection:time.sleep(2)
    listener.close()
thread=threading.Thread(target=stall);thread.start()
result=subprocess.run([binary,'-w','1','127.0.0.1',str(listener.getsockname()[1])],input=b'',capture_output=True,timeout=4)
assert result.returncode==1 and b'timed out' in result.stderr.lower(),result.stderr
thread.join()
# Connection refusal and invalid options produce failure without a retry.
listener=socket.socket();listener.bind(('127.0.0.1',0));port=listener.getsockname()[1];listener.close()
assert subprocess.run([binary,'127.0.0.1',str(port)],input=b'',capture_output=True).returncode==1
for args in ([],['example.test','80'],['127.0.0.1','0'],['127.0.0.1','65536'],['-w','0','127.0.0.1','80'],['-w','3601','127.0.0.1','80'],['127.0.0.1','-1']):
    assert subprocess.run([binary,*args],capture_output=True).returncode==2,args
print('netcat: binary duplex, early peer FIN, stdin EOF, timeout/refusal and arguments passed')
