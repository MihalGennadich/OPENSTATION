"""Android protocol regression test; enable with OPENSTATION_ADB_SERIAL and ANDROID_SDK_ROOT."""
import http.server,json,os,pathlib,shlex,subprocess,threading,unittest,uuid
ROOT=pathlib.Path(__file__).resolve().parents[1]/'music-assistant'
class Fixture(http.server.BaseHTTPRequestHandler):
 def log_message(self,*args):pass
 def do_POST(self):
  command=json.loads(self.rfile.read(int(self.headers['Content-Length'])))['command']
  if command=='player_queues/get_active_queue':
   result={'active':True,'available':True,'state':'playing','queue_id':'fixture-player','current_item':{'queue_item_id':'queue-a','name':'Fixture','media_item':{'uri':'fixture://track/a','provider':'fixture','item_id':'a','media_type':'track','name':'Fixture','favorite':False}}}
  elif command=='music/favorites/add_item':result=None
  elif command=='music/item_by_uri':
   if self.path=='/read_failure':self.send_response(503);self.end_headers();return
   result={'provider':'library','item_id':'1','uri':'library://track/1','favorite':self.path!='/no_effect'}
  else:self.send_response(400);self.end_headers();return
  body=json.dumps(result).encode();self.send_response(200);self.send_header('Connection','close');self.send_header('Content-Type','application/json');self.send_header('Content-Length',str(len(body)));self.end_headers();self.wfile.write(body)

@unittest.skipUnless(os.environ.get('OPENSTATION_ADB_SERIAL') and os.environ.get('ANDROID_SDK_ROOT'),'explicit Android test device required')
class FavoriteProtocolTests(unittest.TestCase):
 def test_favorite_confirmation_and_stale_queue(self):
  adb=[str(pathlib.Path(os.environ['ANDROID_SDK_ROOT'])/'platform-tools'/('adb.exe' if os.name=='nt' else 'adb')),'-s',os.environ['OPENSTATION_ADB_SERIAL']]
  server=http.server.HTTPServer(('127.0.0.1',0),Fixture);port=server.server_port
  thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
  remote='/data/local/tmp/ma-favorite-test-'+uuid.uuid4().hex+'.jar'
  try:
   subprocess.run(adb+['reverse','tcp:'+str(port),'tcp:'+str(port)],capture_output=True,check=True)
   subprocess.run(adb+['push',str(ROOT/'plugin.jar'),remote],capture_output=True,check=True)
   for case,action in [('confirmed','like'),('no_effect','like'),('read_failure','like'),('stale','status')]:
    with self.subTest(case=case):
     settings={'api_url':'http://127.0.0.1:'+str(port)+'/'+case,'token':'fixture-token','player_id':'fixture-player'}
     command='CLASSPATH='+shlex.quote(remote)+' OPENSTATION_SETTINGS_JSON='+shlex.quote(json.dumps(settings))+" OPENSTATION_ARGS_JSON='{}' /system/bin/app_process /system/bin MusicAssistantPlugin "+action
     result=subprocess.run(adb+['shell',command],capture_output=True,text=True,encoding='utf-8',timeout=30)
     data=json.loads(result.stdout.strip().splitlines()[-1])
     if case=='confirmed':self.assertTrue(data['ok'] and data['confirmed'] and data['favorite'])
     elif case=='stale':self.assertTrue(data['current_item']['media_item']['favorite']);self.assertTrue(data['current_item']['media_item']['favorite_known'])
     else:self.assertFalse(data['ok']);self.assertFalse(data.get('confirmed',False));self.assertNotEqual(result.returncode,0)
  finally:
   subprocess.run(adb+['reverse','--remove','tcp:'+str(port)],capture_output=True)
   subprocess.run(adb+['shell','rm',remote],capture_output=True)
   server.shutdown();server.server_close();thread.join(timeout=2)
if __name__=='__main__':unittest.main()
