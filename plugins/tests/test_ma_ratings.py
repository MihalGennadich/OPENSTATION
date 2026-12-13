"""Run the actual Android DEX against a stateful MA API fixture (no real ratings)."""
import http.server,json,os,pathlib,shlex,subprocess,threading,time,unittest,uuid
ROOT=pathlib.Path(__file__).resolve().parents[1]/'music-assistant'
URI='fixture://track/a'
class Fixture(http.server.BaseHTTPRequestHandler):
 cases={}
 def log_message(self,*args):pass
 def do_POST(self):
  c=self.cases[self.path];req=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
  command,args=req['command'],req['args'];c['calls'].append(req)
  if command=='info':result={'server_version':c.get('version','2.11.0rc3')}
  elif command=='player_queues/get_active_queue':
   if c.get('queue_read_failure') and c['mutations']:self.send_error(503);return
   result={'active':not c.get('inactive'),'available':True,'state':c.get('state','playing'),'queue_id':'fixture-player',
    'current_item':{'queue_item_id':'queue-a','media_item':{'uri':URI,'provider':'fixture','item_id':'a',
    'media_type':c.get('type','track'),'favorite':False}}}
   if c.get('no_item'):result.pop('current_item')
   if c.get('advanced'):
    result['current_item']['media_item']['uri']='fixture://track/b'
    result['current_item']['queue_item_id']='queue-b'
   if c['mutations']:
    if c.get('pause_after_rating'):result['state']='paused'
    if c.get('queue_changed'):result['queue_id']='other-queue'
  elif command=='player_queues/next':
   c['next_calls'].append(req)
   if c.get('next_denied'):self.send_error(401);return
   if not c.get('next_no_effect'):c['advanced']=True
   if c.get('next_lost_reply'):self.close_connection=True;return
   if c.get('next_timeout_reply'):time.sleep(15);self.close_connection=True;return
   result=None
  elif command=='music/item_by_uri':
   if c.get('read_failure') or (c.get('verify_failure') and c['mutations']):self.send_error(503);return
   result={'provider':'library','item_id':'1','uri':'library://track/1','media_type':'track','favorite':c['value']}
   if c.get('missing_favorite'):result.pop('favorite')
  elif command in ('music/favorites/set_item','music/favorites/add_item','music/favorites/remove_item'):
   c['mutations'].append(req)
   if c.get('denied'):self.send_error(401);return
   if not c.get('no_effect'):c['value']=True if command.endswith('add_item') else False if command.endswith('remove_item') else args['favorite']
   c['advanced']=c.get('advance',False)
   if c.get('lost_reply'):self.close_connection=True;return
   if c.get('timeout_reply'):time.sleep(15);self.close_connection=True;return
   result=None
  else:self.send_error(400);return
  body=json.dumps(result).encode();self.send_response(200);self.send_header('Connection','close');self.send_header('Content-Type','application/json');self.send_header('Content-Length',str(len(body)));self.end_headers();self.wfile.write(body)

@unittest.skipUnless(os.environ.get('OPENSTATION_ADB_SERIAL') and os.environ.get('ANDROID_SDK_ROOT'),'explicit Android test device required')
class RatingProtocolTests(unittest.TestCase):
 @classmethod
 def setUpClass(cls):
  cls.adb=[str(pathlib.Path(os.environ['ANDROID_SDK_ROOT'])/'platform-tools'/('adb.exe' if os.name=='nt' else 'adb')),'-s',os.environ['OPENSTATION_ADB_SERIAL']]
  cls.server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Fixture);cls.port=cls.server.server_port
  cls.thread=threading.Thread(target=cls.server.serve_forever,daemon=True);cls.thread.start()
  cls.remote='/data/local/tmp/ma-ratings-test-'+uuid.uuid4().hex+'.jar'
  subprocess.run(cls.adb+['reverse','tcp:'+str(cls.port),'tcp:'+str(cls.port)],capture_output=True,check=True)
  subprocess.run(cls.adb+['push',str(ROOT/'plugin.jar'),cls.remote],capture_output=True,check=True)
 @classmethod
 def tearDownClass(cls):
  subprocess.run(cls.adb+['reverse','--remove','tcp:'+str(cls.port)],capture_output=True)
  subprocess.run(cls.adb+['shell','rm',cls.remote],capture_output=True)
  cls.server.shutdown();cls.server.server_close();cls.thread.join(timeout=2)
 def call(self,action,previous=None,args=None,**options):
  path='/'+uuid.uuid4().hex;c=Fixture.cases[path]=dict(value=previous,calls=[],mutations=[],next_calls=[],**options)
  settings={'api_url':'http://127.0.0.1:'+str(self.port)+path,'token':'fixture-token','player_id':'fixture-player'}
  command='CLASSPATH='+shlex.quote(self.remote)+' OPENSTATION_SETTINGS_JSON='+shlex.quote(json.dumps(settings))+' OPENSTATION_ARGS_JSON='+shlex.quote(json.dumps(args or {}))+' /system/bin/app_process /system/bin MusicAssistantPlugin '+action
  p=subprocess.run(self.adb+['shell',command],capture_output=True,text=True,encoding='utf-8',timeout=30)
  result=json.loads(p.stdout.strip().splitlines()[-1]);self.assertEqual(p.returncode==0,result['ok'],result)
  self.assertLessEqual(len(c['mutations']),1,'rating write must never be repeated')
  self.assertLessEqual(len(c['next_calls']),1,'Next must never be repeated')
  return result,c
 def test_all_rating_transitions(self):
  for action in ('like','dislike','unlike','undislike','clear_rating'):
   for previous in (None,True,False):
    expected=True if action=='like' else False if action=='dislike' else previous if action=='unlike' and previous is not True else previous if action=='undislike' and previous is not False else None
    with self.subTest(action=action,previous=previous):
     r,c=self.call(action,previous);self.assertTrue(r['ok'] and r['confirmed'],(r,c))
     self.assertIs(r['favorite'],expected);self.assertIs(c['value'],expected)
     self.assertEqual(r['changed'],previous is not expected);self.assertEqual(len(c['mutations']),int(previous is not expected))
     self.assertEqual(r['rating'],'liked' if expected is True else 'disliked' if expected is False else 'unrated')
     if c['mutations']:self.assertEqual(c['mutations'][0]['args']['item'],URI)
     self.assertEqual(len(c['next_calls']),int(action=='dislike'))
     if action=='dislike':
      self.assertEqual(r['confirmationText'],'Дизлайк поставлен');self.assertEqual(r['next_status'],'advanced')
      self.assertEqual(c['next_calls'][0]['args'],{'queue_id':'fixture-player'})
 def test_status_distinguishes_null_false_and_unknown(self):
  for previous in (None,False,True):
   with self.subTest(previous=previous):
    r,_=self.call('status',previous);item=r['current_item']['media_item']
    self.assertTrue(item['favorite_known']);self.assertIs(item['favorite'],previous)
  for options in ({'read_failure':True},{'missing_favorite':True},{'previous':'false'}):
   with self.subTest(options=options):
    r,_=self.call('status',**options);item=r['current_item']['media_item']
    self.assertFalse(item['favorite_known']);self.assertNotIn('favorite',item)
 def test_queue_advance_keeps_original_uri(self):
  r,c=self.call('dislike',True,advance=True);self.assertTrue(r['ok'] and r['confirmed']);self.assertTrue(c['advanced'])
  self.assertEqual(r['uri'],URI)
  self.assertTrue(all(x['args']['uri']==URI for x in c['calls'] if x['command']=='music/item_by_uri'))
  self.assertEqual(c['next_calls'],[]);self.assertEqual(r['next_status'],'already_changed')
 def test_failed_or_unconfirmed_write_is_not_success(self):
  for options in ({'no_effect':True},{'verify_failure':True},{'denied':True}):
   with self.subTest(options=options):
    r,c=self.call('dislike',True,**options);self.assertFalse(r['ok']);self.assertFalse(r.get('confirmed',False))
    self.assertFalse(r['retry_mutation']);self.assertEqual(len(c['mutations']),1)
    self.assertEqual(c['next_calls'],[]);self.assertNotIn('confirmationText',r)
 def test_lost_reply_is_reconciled_without_repeat(self):
  for action,previous,expected in (('like',False,True),('dislike',True,False),('clear_rating',False,None)):
   with self.subTest(action=action):
    r,c=self.call(action,previous,lost_reply=True);self.assertTrue(r['ok'] and r['confirmed'],r)
    self.assertIs(r['favorite'],expected);self.assertEqual(len(c['mutations']),1)
 def test_timeout_preserves_confirmation_budget(self):
  r,c=self.call('dislike',True,timeout_reply=True);self.assertTrue(r['ok'] and r['confirmed'],r);self.assertEqual(len(c['mutations']),1)
  self.assertEqual(len(c['next_calls']),1)
 def test_next_lost_response_is_read_back_without_repeat(self):
  for option in ('next_lost_reply','next_timeout_reply'):
   with self.subTest(option=option):
    r,c=self.call('dislike',True,**{option:True});self.assertTrue(r['ok'] and r['confirmed'],r)
    self.assertEqual(len(c['next_calls']),1);self.assertEqual(r['confirmationText'],'Дизлайк поставлен')
 def test_next_failure_preserves_successful_rating(self):
  for option in ('next_denied','next_no_effect','pause_after_rating','queue_changed','queue_read_failure'):
   with self.subTest(option=option):
    r,c=self.call('dislike',True,**{option:True});self.assertFalse(r['ok'] or r['confirmed'],r)
    self.assertTrue(r['rating_confirmed']);self.assertIs(c['value'],False);self.assertIs(r['favorite'],False)
    self.assertFalse(r['retry_mutation']);self.assertNotIn('confirmationText',r)
    self.assertEqual(r['code'],'dislike_saved_next_unconfirmed')
    self.assertEqual(len(c['next_calls']),int(option.startswith('next_')))
 def test_paused_player_is_not_rated_or_started(self):
  r,c=self.call('dislike',True,state='paused');self.assertFalse(r['ok'])
  self.assertEqual(c['mutations'],[]);self.assertEqual(c['next_calls'],[])
 def test_refuse_nontrack_missing_item_and_unreadable_original(self):
  for options in ({'type':'radio'},{'no_item':True},{'inactive':True},{'read_failure':True},{'missing_favorite':True},{'previous':'false'}):
   with self.subTest(options=options):
    r,c=self.call('dislike',**options);self.assertFalse(r['ok']);self.assertEqual(c['mutations'],[])
 def test_legacy_like_and_unlike_remain_available(self):
  for action,previous,expected,endpoint in (('like',False,True,'add_item'),('unlike',True,False,'remove_item')):
   with self.subTest(action=action):
    r,c=self.call(action,previous,version='2.10.13');self.assertTrue(r['ok'] and r['confirmed'],r)
    self.assertIs(r['favorite'],expected);self.assertEqual(c['mutations'][0]['command'],'music/favorites/'+endpoint)
  for action in ('dislike','undislike','clear_rating'):
   with self.subTest(action=action):
    r,c=self.call(action,True,version='2.10.13');self.assertEqual(r['error'],'native_ratings_require_ma_2_11');self.assertEqual(c['mutations'],[])
 def test_explicit_library_id_is_validated_and_pinned(self):
  r,c=self.call('unlike',True,args={'library_item_id':'123'});self.assertTrue(r['ok'] and r['confirmed'])
  self.assertEqual(c['mutations'][0]['args']['item'],'library://track/123')
  self.assertFalse(any(x['command'].startswith('player_queues/') for x in c['calls']))
  r,c=self.call('unlike',True,args={'library_item_id':'spotify://track/a'})
  self.assertEqual(r['error'],'invalid_library_item_id');self.assertEqual(c['mutations'],[])
if __name__=='__main__':unittest.main()
