"""Package checks and opt-in read-only checks of the real Android runner."""
import hashlib,json,os,unittest,urllib.request,urllib.error,zipfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]/'music-assistant'
MF=json.loads((ROOT/'plugin.json').read_text(encoding='utf-8'))
TOOLS={t['name'].removeprefix('plugin_ma_'):t for t in MF['tools']}
class PackageTests(unittest.TestCase):
    def test_payload_hashes(self):
        for f in MF['files']:
            data=(ROOT/f['path']).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(),f['sha256'])
            self.assertLess(len(data),512*1024)
    def test_dex_package(self):
        with zipfile.ZipFile(ROOT/'plugin.jar') as z:self.assertTrue(z.read('classes.dex').startswith(b'dex\n'))
    def test_fixed_commands(self):
        for name,t in TOOLS.items():self.assertEqual(t['runner'],{'type':'shell','command':'/system/bin/sh ./run.sh '+name,'timeoutSec':5 if name=='service_status' else 25})
    def test_tools_and_actions_match(self):
        self.assertEqual(len(TOOLS),34)
        for a in MF['actions']:
            if a['id'] in TOOLS:self.assertEqual(a['runner'],TOOLS[a['id']]['runner'])
    def test_no_private_defaults(self):
        self.assertTrue(all(s['default']=='' for s in MF['settingsSchema'] if not s['key'].startswith('duck_') and s['key']!='airplay_autostart'))
        self.assertEqual(next(s['type'] for s in MF['settingsSchema'] if s['key']=='token'),'secret')
    def test_ducking_opt_in(self):
        settings={s['key']:s for s in MF['settingsSchema']}
        self.assertIs(settings['duck_enabled']['default'],False)
        self.assertIs(settings['airplay_autostart']['default'],False)
        self.assertEqual(settings['duck_percent']['default'],90)
        self.assertNotIn('duck_db',settings)
        self.assertEqual({f['path'] for f in MF['files']},{'run.sh','duck.sh','plugin.jar','worker-client'})
        self.assertEqual({a['id'] for a in MF['actions']} - set(TOOLS),{'duck_status','duck_ensure','receiver_status'})
    def test_required_extension_tools(self):
        self.assertTrue({'sleep_timer','seek','repeat','shuffle','queue_items','queue_edit','playlists','playlist_create','playlist_tracks','playlist_add','playlist_remove','save_queue','task_status','history'}.issubset(TOOLS))
        self.assertIn('expected_uri',TOOLS['playlist_remove']['required'])
        self.assertNotIn('transfer',TOOLS)
    def test_native_rating_contract(self):
        self.assertEqual(MF['musicService']['actions']['dislike'],'plugin_ma_dislike')
        self.assertEqual(TOOLS['unlike']['required'],[])
        for name in ('dislike','undislike','clear_rating'):self.assertEqual(TOOLS[name]['parameters'],{})
        self.assertNotIn('clear_rating',MF['musicService']['actions'])
    def test_queue_resolved_in_code(self):
        for name in ('pause','resume','stop','next','previous','enqueue'):self.assertNotIn('queue_id',TOOLS[name]['parameters'])
        self.assertEqual(TOOLS['like']['parameters'],{})
    def test_script_lf(self):self.assertNotIn(b'\r',(ROOT/'run.sh').read_bytes())

@unittest.skipUnless(os.environ.get('OPENSTATION_TEST_URL'),'set OPENSTATION_TEST_URL for installed 1.3.0')
class InstalledRunnerTests(unittest.TestCase):
    def call(self,action,args=None):
        req=urllib.request.Request(os.environ['OPENSTATION_TEST_URL'].rstrip('/')+'/api/plugins/run',data=json.dumps({'id':'music-assistant','actionId':action,'args':args or {}}).encode(),headers={'Content-Type':'application/json'})
        try:r=urllib.request.urlopen(req,timeout=28)
        except urllib.error.HTTPError as e:r=e
        with r:d=json.load(r)
        self.assertIn('json',d)
        self.assertLessEqual(len(d['output'].encode()),12000)
        return d
    def test_players(self):
        d=self.call('players');self.assertTrue(d['ok']);self.assertIn('players',d['json'])
    def test_status(self):
        d=self.call('status');self.assertTrue(d['ok']);self.assertIn('active',d['json'])
        self.assertNotIn('streamdetails',d['output']);self.assertNotIn('metadata',d['output'])
    def test_invalid_type(self):
        d=self.call('search',{'query':'test','media_type':'unsupported'})
        self.assertFalse(d['ok']);self.assertEqual(d['json']['error'],'invalid_media_type')
    def test_missing_uri(self):
        d=self.call('play_uri');self.assertFalse(d['ok']);self.assertEqual(d['json']['error'],'missing_uri')
    def test_extension_argument_validation(self):
        cases=[('play_uri',{'collection':True,'shuffle':'maybe'},'invalid_shuffle'),
               ('sleep_timer',{'operation':'set','seconds':-1},'invalid_seconds'),
               ('seek',{'mode':'absolute','seconds':-10},'invalid_seconds'),
               ('seek',{'mode':'relative','seconds':1.5},'invalid_seconds'),
               ('repeat',{'mode':'invalid'},'invalid_mode'),
               ('shuffle',{'enabled':'maybe'},'invalid_enabled'),
               ('queue_items',{'limit':10000},'invalid_limit'),
               ('queue_edit',{'operation':'erase'},'invalid_operation'),
               ('playlist_add',{'playlist_id':'external://playlist/test'},'invalid_playlist_id'),
               ('playlist_remove',{'playlist_id':'1','position':1},'missing_expected_uri'),
               ('history',{'media_type':'invalid'},'invalid_media_type')]
        for action,args,error in cases:
            with self.subTest(action=action,args=args):
                d=self.call(action,args);self.assertFalse(d['ok']);self.assertEqual(d['json']['error'],error)
    def test_extension_reads(self):
        for action in ('sleep_timer','playlists','history','queue_items','duck_status'):
            with self.subTest(action=action):self.assertTrue(self.call(action)['ok'])
    def test_invalid_library_id(self):
        d=self.call('unlike',{'library_item_id':'spotify://track/not-a-library-id'})
        self.assertFalse(d['ok']);self.assertEqual(d['json']['error'],'invalid_library_item_id')
if __name__=='__main__':unittest.main()
