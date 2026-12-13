"""Android protocol test: lost launch replies never cause a duplicate mutation."""
import http.server,json,os,pathlib,shlex,subprocess,threading,unittest,uuid,time
ROOT=pathlib.Path(__file__).resolve().parents[1]/'music-assistant'
class Fixture(http.server.BaseHTTPRequestHandler):
 counts={}; launched={}
 def log_message(self,*args):pass
 def do_POST(self):
  command=json.loads(self.rfile.read(int(self.headers['Content-Length'])))['command']
  case=self.path
  if command=='player_queues/play_media':
   self.counts[case]=self.counts.get(case,0)+1;self.launched[case]=True
   if case=='/normal':
    self.send_response(200);self.send_header('Connection','close');self.send_header('Content-Length','4');self.end_headers();self.wfile.write(b'null');return
   if case=='/timeout':time.sleep(15)
   if case=='/denied':self.send_response(401);self.end_headers();return
   if case=='/server_error':self.send_response(503);self.end_headers();return
   self.close_connection=True;return
  if command!='player_queues/get_active_queue':self.send_response(400);self.end_headers();return
  applied=self.launched.get(case,False)
  if applied and case=='/unreadable':self.send_response(503);self.end_headers();return
  item='new' if applied and case in ('/applied','/server_error','/timeout','/normal') else 'old'
  result={'active':True,'available':True,'state':'playing','queue_id':'fixture-player','current_item':{'queue_item_id':item,'name':'Fixture','media_item':{'uri':'fixture://track/'+item}}}
  body=json.dumps(result).encode();self.send_response(200);self.send_header('Connection','close');self.send_header('Content-Length',str(len(body)));self.end_headers();self.wfile.write(body)
@unittest.skipUnless(os.environ.get('OPENSTATION_ADB_SERIAL') and os.environ.get('ANDROID_SDK_ROOT'),'explicit Android device required')
class PlaybackTests(unittest.TestCase):
 def test_lost_launch_response(self):
  adb=[str(pathlib.Path(os.environ['ANDROID_SDK_ROOT'])/'platform-tools'/('adb.exe' if os.name=='nt' else 'adb')),'-s',os.environ['OPENSTATION_ADB_SERIAL']]
  server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Fixture);port=server.server_port
  thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
  remote='/data/local/tmp/ma-playback-test-'+uuid.uuid4().hex+'.jar'
  try:
   subprocess.run(adb+['reverse','tcp:'+str(port),'tcp:'+str(port)],check=True,capture_output=True)
   subprocess.run(adb+['push',str(ROOT/'plugin.jar'),remote],check=True,capture_output=True)
   for case in ('applied','unchanged','unreadable','denied','server_error','timeout','normal'):
    with self.subTest(case=case):
     settings={'api_url':'http://127.0.0.1:'+str(port)+'/'+case,'token':'fixture-token','player_id':'fixture-player','default_uri':'fixture://playlist/test'}
     command='CLASSPATH='+shlex.quote(remote)+' OPENSTATION_SETTINGS_JSON='+shlex.quote(json.dumps(settings))+" OPENSTATION_ARGS_JSON='{}' /system/bin/app_process /system/bin MusicAssistantPlugin play_default"
     result=subprocess.run(adb+['shell',command],capture_output=True,text=True,encoding='utf8',timeout=30)
     data=json.loads(result.stdout.strip().splitlines()[-1])
     self.assertEqual(Fixture.counts.get('/'+case),1,'mutation must never be retried')
     if case in ('applied','server_error','timeout','normal'):self.assertTrue(data['ok'] and data['confirmed'] and data['reconciled'])
     else:
      self.assertFalse(data['ok']);self.assertFalse(data.get('confirmed',False));self.assertFalse(data['retry_mutation'])
      if case=='denied':self.assertEqual(data['error'],'http_401')
      else:self.assertEqual(data['code'],'outcome_unconfirmed')
  finally:
   subprocess.run(adb+['reverse','--remove','tcp:'+str(port)],capture_output=True)
   subprocess.run(adb+['shell','rm',remote],capture_output=True)
   server.shutdown();server.server_close();thread.join(timeout=2)
if __name__=='__main__':unittest.main()
