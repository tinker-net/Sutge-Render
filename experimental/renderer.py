#!/usr/bin/env python3
"""Experimental WAV-only renderer. Run on a trusted LAN."""
import argparse, http.server, ipaddress, os, signal, socket, struct, subprocess, threading, time, uuid
import xml.etree.ElementTree as ET
from xml.sax.saxutils import escape
from urllib.parse import urlsplit

AV="AVTransport"; RC="RenderingControl"; CM="ConnectionManager"
SOAP="http://schemas.xmlsoap.org/soap/envelope/"
DEVICE="urn:schemas-upnp-org:device:MediaRenderer:1"
def urn(s): return "urn:schemas-upnp-org:service:"+s+":1"
def xml(s): return escape(str(s))
# Argument names and related state variables; direction is inferred from tuple side.
A={
AV:{
"SetAVTransportURI":("InstanceID CurrentURI CurrentURIMetaData",""),
"SetNextAVTransportURI":("InstanceID NextURI NextURIMetaData",""),
"Play":("InstanceID Speed",""),"Stop":("InstanceID",""),
"GetTransportInfo":("InstanceID","CurrentTransportState CurrentTransportStatus CurrentSpeed"),
"GetPositionInfo":("InstanceID","Track TrackDuration TrackMetaData TrackURI RelTime AbsTime RelCount AbsCount"),
"GetMediaInfo":("InstanceID","NrTracks MediaDuration CurrentURI CurrentURIMetaData NextURI NextURIMetaData PlayMedium RecordMedium WriteStatus"),
"GetTransportSettings":("InstanceID","PlayMode RecQualityMode"),
"SetPlayMode":("InstanceID NewPlayMode",""),
"GetCurrentTransportActions":("InstanceID","Actions"),
"GetDeviceCapabilities":("InstanceID","PlayMedia RecMedia RecQualityModes")},
RC:{"GetVolume":("InstanceID Channel","CurrentVolume"),"GetMute":("InstanceID Channel","CurrentMute")},
CM:{"GetProtocolInfo":("","Source Sink"),"GetCurrentConnectionIDs":("","ConnectionIDs"),
"GetCurrentConnectionInfo":("ConnectionID","RcsID AVTransportID ProtocolInfo PeerConnectionManager PeerConnectionID Direction Status")}}
SINK="http-get:*:audio/wav:*,http-get:*:audio/x-wav:*"
TYPES={"InstanceID":"ui4","Track":"ui4","NrTracks":"ui4","ConnectionID":"i4","RcsID":"i4","AVTransportID":"i4","PeerConnectionID":"i4","RelCount":"i4","AbsCount":"i4","CurrentVolume":"ui2","CurrentMute":"boolean"}
ALIASES={AV:{"CurrentTransportState":"TransportState","CurrentTransportStatus":"TransportStatus","CurrentSpeed":"TransportPlaySpeed","Speed":"TransportPlaySpeed","NewPlayMode":"CurrentPlayMode","PlayMode":"CurrentPlayMode","Track":"CurrentTrack","TrackURI":"CurrentTrackURI","TrackMetaData":"CurrentTrackMetaData","TrackDuration":"CurrentTrackDuration","NrTracks":"NumberOfTracks","MediaDuration":"CurrentMediaDuration","CurrentURI":"AVTransportURI","CurrentURIMetaData":"AVTransportURIMetaData","NextURI":"NextAVTransportURI","NextURIMetaData":"NextAVTransportURIMetaData","Actions":"CurrentTransportActions","RelTime":"RelativeTimePosition","AbsTime":"AbsoluteTimePosition","RelCount":"RelativeCounterPosition","AbsCount":"AbsoluteCounterPosition","PlayMedium":"PlaybackStorageMedium","RecordMedium":"RecordStorageMedium","WriteStatus":"RecordMediumWriteStatus","RecQualityMode":"CurrentRecordQualityMode","PlayMedia":"PossiblePlaybackStorageMedia","RecMedia":"PossibleRecordStorageMedia","RecQualityModes":"PossibleRecordQualityModes","InstanceID":"A_ARG_TYPE_InstanceID"},RC:{"InstanceID":"A_ARG_TYPE_InstanceID","Channel":"A_ARG_TYPE_Channel","CurrentVolume":"Volume","CurrentMute":"Mute"},CM:{"Source":"SourceProtocolInfo","Sink":"SinkProtocolInfo","ConnectionIDs":"CurrentConnectionIDs","ConnectionID":"A_ARG_TYPE_ConnectionID","RcsID":"A_ARG_TYPE_RcsID","AVTransportID":"A_ARG_TYPE_AVTransportID","ProtocolInfo":"A_ARG_TYPE_ProtocolInfo","PeerConnectionManager":"A_ARG_TYPE_ConnectionManager","PeerConnectionID":"A_ARG_TYPE_ConnectionID","Direction":"A_ARG_TYPE_Direction","Status":"A_ARG_TYPE_ConnectionStatus"}}
def scpd(s):
    variables={}; actions=[]
    for action,(ins,outs) in A[s].items():
        args=[]
        for direction,names in (("in",ins),("out",outs)):
            for n in names.split():
                v=ALIASES[s].get(n,n); variables[v]=TYPES.get(n,"string")
                args.append(f"<argument><name>{n}</name><direction>{direction}</direction><relatedStateVariable>{v}</relatedStateVariable></argument>")
        actions.append(f"<action><name>{action}</name>"+("<argumentList>"+"".join(args)+"</argumentList>" if args else "")+"</action>")
    vs="".join(f'<stateVariable sendEvents="no"><name>{v}</name><dataType>{t}</dataType></stateVariable>' for v,t in variables.items())
    return '<scpd xmlns="urn:schemas-upnp-org:service-1-0"><specVersion><major>1</major><minor>0</minor></specVersion><actionList>'+"".join(actions)+'</actionList><serviceStateTable>'+vs+'</serviceStateTable></scpd>'
class Fault(Exception):
    def __init__(self,code,msg): self.code=code; self.msg=msg
class Player:
    def __init__(self,device):
        self.device=device; self.lock=threading.RLock(); self.uri=self.meta=self.next_uri=self.next_meta=""; self.state="NO_MEDIA_PRESENT"; self.status="OK"; self.gen=0; self.proc=[]
    def stop(self):
        self.gen+=1
        for p in self.proc:
            if p.poll() is None: p.kill()
        self.proc=[]; self.state="STOPPED" if self.uri else "NO_MEDIA_PRESENT"; self.status="OK"
    def play(self):
        if not self.uri: raise Fault(701,"Transition not available")
        if self.state in ("PLAYING","TRANSITIONING"): return
        self.gen+=1; g=self.gen; self.state="TRANSITIONING"; self.status="OK"
        try:
            c=subprocess.Popen(["curl","--fail","--silent","--show-error","--location","--max-redirs","5","--proto","=http,https","--proto-redir","=http,https","--connect-timeout","5","--speed-limit","1","--speed-time","10","--",self.uri],stdout=subprocess.PIPE)
            self.proc=[c]
            p=subprocess.Popen(["aplay","-q","-D",self.device,"--disable-resample","--disable-channels","--disable-format","--disable-softvol","-t","wav"],stdin=c.stdout)
            self.proc.append(p); c.stdout.close()
        except OSError:
            self.stop(); self.status="ERROR_OCCURRED"; raise Fault(501,"Playback launch failed")
        self.state="PLAYING"
        def wait():
            rc=p.wait()
            if c.poll() is None and rc: c.kill()
            cr=c.wait()
            with self.lock:
                if g!=self.gen:return
                self.proc=[]; self.state="STOPPED"
                if rc or cr:self.status="ERROR_OCCURRED"; return
                if self.next_uri:
                    self.uri,self.meta=self.next_uri,self.next_meta; self.next_uri=self.next_meta=""
                    try:self.play()
                    except Fault:self.status="ERROR_OCCURRED"
        threading.Thread(target=wait,daemon=True).start()
    def call(self,s,a,d):
        with self.lock:
            if "InstanceID" in d and d["InstanceID"]!="0":raise Fault(718 if s==AV else 702,"Invalid InstanceID")
            if s==AV:
                if a in ("SetAVTransportURI","SetNextAVTransportURI"):
                    next_=a.startswith("SetNext"); prefix="Next" if next_ else "Current"; u=d[prefix+"URI"]; m=d[prefix+"URIMetaData"]
                    if u and (urlsplit(u).scheme not in ("http","https") or not urlsplit(u).hostname):raise Fault(714,"Illegal MIME-type or URI")
                    if next_:self.next_uri,self.next_meta=u,m
                    else:self.stop(); self.uri,self.meta=u,m; self.next_uri=self.next_meta=""; self.state="STOPPED" if u else "NO_MEDIA_PRESENT"
                elif a=="Play":
                    if d["Speed"]!="1":raise Fault(717,"Play speed not supported")
                    self.play()
                elif a=="Stop":self.stop()
                elif a=="SetPlayMode":
                    if d["NewPlayMode"]!="NORMAL":raise Fault(712,"Play mode not supported")
                elif a=="GetTransportInfo":return dict(CurrentTransportState=self.state,CurrentTransportStatus=self.status,CurrentSpeed="1")
                elif a=="GetCurrentTransportActions":return dict(Actions="Stop" if self.state=="PLAYING" else "Play" if self.uri else "")
                elif a=="GetTransportSettings":return dict(PlayMode="NORMAL",RecQualityMode="NOT_IMPLEMENTED")
                elif a=="GetDeviceCapabilities":return dict(PlayMedia="NETWORK",RecMedia="NOT_IMPLEMENTED",RecQualityModes="NOT_IMPLEMENTED")
                elif a=="GetMediaInfo":return dict(NrTracks=int(bool(self.uri)),MediaDuration="NOT_IMPLEMENTED",CurrentURI=self.uri,CurrentURIMetaData=self.meta,NextURI=self.next_uri,NextURIMetaData=self.next_meta,PlayMedium="NETWORK" if self.uri else "NONE",RecordMedium="NOT_IMPLEMENTED",WriteStatus="NOT_IMPLEMENTED")
                elif a=="GetPositionInfo":return dict(Track=int(bool(self.uri)),TrackDuration="NOT_IMPLEMENTED",TrackMetaData=self.meta,TrackURI=self.uri,RelTime="NOT_IMPLEMENTED",AbsTime="NOT_IMPLEMENTED",RelCount=2147483647,AbsCount=2147483647)
                return {}
            if s==RC:
                if d.get("Channel")!="Master":raise Fault(402,"Invalid Args")
                # Fixed output: no software volume or fictitious hardware mixer.
                return {"CurrentVolume":100} if a=="GetVolume" else {"CurrentMute":0}
            if a=="GetProtocolInfo":return dict(Source="",Sink=SINK)
            if a=="GetCurrentConnectionIDs":return dict(ConnectionIDs="0")
            if d.get("ConnectionID")!="0":raise Fault(706,"Invalid connection reference")
            return dict(RcsID=0,AVTransportID=0,ProtocolInfo="",PeerConnectionManager="",PeerConnectionID=-1,Direction="Input",Status="OK")
def main():
    ap=argparse.ArgumentParser(); ap.add_argument("--ip",required=True); ap.add_argument("--device",required=True); ap.add_argument("--name",default="Sutge-Render"); ap.add_argument("--port",type=int,default=49152); args=ap.parse_args()
    ip=str(ipaddress.IPv4Address(args.ip)); uid="uuid:"+str(uuid.uuid5(uuid.NAMESPACE_DNS,"sutge-render:"+socket.gethostname()+":"+args.name))
    player=Player(args.device)
    services="".join(f"<service><serviceType>{urn(s)}</serviceType><serviceId>urn:upnp-org:serviceId:{s}</serviceId><SCPDURL>/{s}.xml</SCPDURL><controlURL>/{s}/control</controlURL><eventSubURL>/{s}/event</eventSubURL></service>" for s in A)
    desc=f'<root xmlns="urn:schemas-upnp-org:device-1-0"><specVersion><major>1</major><minor>0</minor></specVersion><device><deviceType>{DEVICE}</deviceType><friendlyName>{xml(args.name)}</friendlyName><manufacturer>Sutge</manufacturer><modelName>Sutge-Render experimental</modelName><UDN>{uid}</UDN><serviceList>{services}</serviceList></device></root>'
    class Handler(http.server.BaseHTTPRequestHandler):
        def setup(self):super().setup();self.connection.settimeout(10)
        def reply(self,code,body):
            b=body.encode();self.send_response(code);self.send_header("Content-Type",'text/xml; charset="utf-8"');self.send_header("Content-Length",str(len(b)));self.end_headers();self.wfile.write(b)
        def do_GET(self):
            if self.path=="/device.xml":self.reply(200,desc)
            elif self.path[1:-4] in A and self.path.endswith(".xml"):self.reply(200,scpd(self.path[1:-4]))
            else:self.send_error(404)
        def do_POST(self):
            try:
                s=self.path.split("/")[1]
                if s not in A or self.path!=f"/{s}/control":raise Fault(401,"Invalid Action")
                length=int(self.headers.get("Content-Length","0"))
                if not 0<length<=262144:raise Fault(402,"Invalid Args")
                body=ET.fromstring(self.rfile.read(length)).find("{"+SOAP+"}Body")
                if body is None or len(body)!=1:raise Fault(402,"Invalid Args")
                node=body[0]; a=node.tag.split("}")[-1]
                if node.tag!="{"+urn(s)+"}"+a or a not in A[s]:raise Fault(401,"Invalid Action")
                d={e.tag.split("}")[-1]:e.text or "" for e in node}
                if set(d)!=set(A[s][a][0].split()):raise Fault(402,"Invalid Args")
                result=player.call(s,a,d)
                inner=f'<u:{a}Response xmlns:u="{urn(s)}">'+"".join(f"<{k}>{xml(v)}</{k}>" for k,v in result.items())+f"</u:{a}Response>"; code=200
            except (Fault,ValueError,ET.ParseError,IndexError) as e:
                f=e if isinstance(e,Fault) else Fault(402,"Invalid Args"); code=500
                inner=f'<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>{f.code}</errorCode><errorDescription>{xml(f.msg)}</errorDescription></UPnPError></detail></s:Fault>'
            self.reply(code,f'<s:Envelope xmlns:s="{SOAP}" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>{inner}</s:Body></s:Envelope>')
    httpd=http.server.ThreadingHTTPServer((ip,args.port),Handler)
    group="239.255.255.250"; sock=socket.socket(socket.AF_INET,socket.SOCK_DGRAM,socket.IPPROTO_UDP);sock.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1);sock.bind(("",1900));sock.setsockopt(socket.IPPROTO_IP,socket.IP_ADD_MEMBERSHIP,socket.inet_aton(group)+socket.inet_aton(ip));sock.setsockopt(socket.IPPROTO_IP,socket.IP_MULTICAST_IF,socket.inet_aton(ip));sock.settimeout(1)
    targets=["upnp:rootdevice",uid,DEVICE]+[urn(s) for s in A]; location=f"http://{ip}:{args.port}/device.xml"
    def usn(t):return uid if t==uid else uid+"::"+t
    def notify(alive):
        for t in targets:
            msg=f"NOTIFY * HTTP/1.1\r\nHOST: {group}:1900\r\nNT: {t}\r\nNTS: ssdp:{'alive' if alive else 'byebye'}\r\nUSN: {usn(t)}\r\n"
            if alive:msg+=f"CACHE-CONTROL: max-age=1800\r\nLOCATION: {location}\r\nSERVER: Linux UPnP/1.0 Sutge-Render/0.1\r\n"
            sock.sendto((msg+"\r\n").encode(),(group,1900))
    done=threading.Event()
    def discovery():
        last=0
        while not done.is_set():
            if time.monotonic()-last>600 or not last:notify(True);last=time.monotonic()
            try:data,addr=sock.recvfrom(8192)
            except socket.timeout:continue
            lines=data.decode(errors="replace").splitlines()
            if not lines or not lines[0].upper().startswith("M-SEARCH "):continue
            headers={k.strip().lower():v.strip() for line in lines[1:] if ":" in line for k,v in [line.split(":",1)]}
            if headers.get("man","").lower()!='"ssdp:discover"':continue
            st=headers.get("st","")
            for t in targets if st=="ssdp:all" else [x for x in targets if x==st]:
                msg=f"HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: {location}\r\nSERVER: Linux UPnP/1.0 Sutge-Render/0.1\r\nST: {t}\r\nUSN: {usn(t)}\r\n\r\n"
                sock.sendto(msg.encode(),addr)
        notify(False)
    th=threading.Thread(target=discovery,daemon=True);th.start()
    def shutdown(*_):threading.Thread(target=httpd.shutdown,daemon=True).start()
    signal.signal(signal.SIGTERM,shutdown);signal.signal(signal.SIGINT,shutdown)
    print(location,flush=True)
    try:httpd.serve_forever()
    finally:
        done.set()
        with player.lock:player.stop()
        th.join(2);sock.close();httpd.server_close()
if __name__=="__main__":main()
