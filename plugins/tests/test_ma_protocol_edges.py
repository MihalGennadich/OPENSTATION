"""Opt-in Android ART protocol tests against a local, scripted MA server.

No device discovery is performed. OPENSTATION_ADB_SERIAL must name an explicitly
chosen test environment. Set ADB_SERVER_SOCKET for a private adb server.
"""
import collections, http.server, json, os, pathlib, shlex, subprocess, threading, time, unittest, uuid

ROOT = pathlib.Path(__file__).resolve().parents[1] / 'music-assistant'
RECORDS = {}

class Fixture(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def answer(self, value, status=200):
        body = json.dumps(value).encode()
        self.send_response(status); self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        command, args = request['command'], request['args']
        case = self.path.strip('/').split('-run-')[0]
        record = RECORDS.setdefault(self.path, {'calls': [], 'counts': collections.Counter(), 'applied': False})
        record['calls'].append({'command': command, 'args': args}); record['counts'][command] += 1
        if case.startswith('shuffle_'):
            if command == 'player_queues/get_active_queue':
                queue = {'active': True, 'available': True, 'state': 'playing', 'queue_id': 'fixture-player'}
                if case != 'shuffle_unknown': queue['shuffle_enabled'] = record.get('enabled', case == 'shuffle_on')
                if record['applied'] and case == 'shuffle_other_queue': queue['queue_id'] = 'another-player'
                return self.answer(queue)
            if command == 'player_queues/shuffle':
                record['applied'] = True
                if case != 'shuffle_ignored': record['enabled'] = args['shuffle_enabled']
                return self.answer(None)
        if command == 'providers':
            return self.answer([{'instance_id': 'reachable', 'available': True}, {'instance_id': 'offline', 'available': False}])
        if command == 'music/tracks/library_items':
            if case == 'collection_read_401': return self.answer({}, 401)
            if case == 'collection_empty': return self.answer([])
            if case == 'collection_bad_item': return self.answer([{'name': 'Missing identity'}])
            if case in ('collection_mapping_alias', 'collection_canonical_alias', 'collection_canonical_other', 'collection_canonical_failure', 'collection_canonical_slow', 'collection_same_id_other_provider'):
                track = {'uri': 'library://track/42', 'item_id': '42', 'provider': 'library', 'media_type': 'track'}
                if case == 'collection_mapping_alias':
                    track['provider_mappings'] = [{'provider_instance': 'stream-one', 'provider_domain': 'stream', 'item_id': 'alias-42'}]
                return self.answer([track])
            offset = args['offset']
            if case == 'collection_too_large':
                return self.answer([{'uri': 'fixture://track/' + str(offset+i), 'is_playable': True} for i in range(200)])
            if case == 'collection_paginated':
                rows = ([{'uri': 'fixture://track/' + str(i), 'is_playable': True} for i in range(197)] +
                        [{'uri': 'fixture://track/0'}, {'uri': 'fixture://track/skip', 'is_playable': False}, {'uri': 'fixture://track/1'}]) if offset == 0 else [
                            {'uri': 'fixture://track/196'}, {'uri': 'fixture://track/197'}, {'uri': 'fixture://track/198'}]
                return self.answer({'items': rows})
            return self.answer([{'uri': 'fixture://track/requested', 'is_playable': True}])
        if command == 'player_queues/get_active_queue':
            changed = record['applied'] and case != 'collection_unchanged'
            queue_id = 'other-queue' if changed and case == 'collection_wrong_queue' else 'fixture-player'
            item = 'new' if changed else 'old'
            uri = ('fixture://track/unrelated' if case == 'collection_unrelated_track' else 'fixture://track/0' if case == 'collection_paginated' else 'fixture://track/requested') if changed else 'fixture://track/original'
            if changed and case in ('collection_mapping_alias', 'collection_canonical_alias', 'collection_canonical_other', 'collection_canonical_failure', 'collection_canonical_slow'):
                uri = 'stream-one://track/alias-42'
            if changed and case == 'collection_same_id_other_provider': uri = 'other-provider://track/42'
            if case == 'collection_unchanged': uri = 'fixture://track/requested'
            return self.answer({'active': True, 'available': True, 'state': 'playing', 'queue_id': queue_id,
                'current_item': {'queue_item_id': item, 'media_item': {'uri': uri, 'provider': 'fixture', 'item_id': item, 'media_type': 'track', 'favorite': False}}})
        if command in ('player_queues/play_media', 'music/favorites/add_item'):
            record['applied'] = True
            if case.endswith('_denied'): return self.answer({}, 401)
            if case.endswith('_503'): return self.answer({}, 503)
            if case in ('like_lost', 'collection_lost'):
                self.close_connection = True
                return
            return self.answer(None)
        if command == 'music/item_by_uri':
            if case.startswith('collection_'):
                if case == 'collection_canonical_slow':
                    time.sleep(2)
                    self.close_connection = True
                    return
                if case == 'collection_canonical_failure': return self.answer({}, 503)
                if case == 'collection_canonical_alias':
                    return self.answer({'uri': 'library://track/42', 'provider': 'library', 'item_id': '42', 'media_type': 'track',
                        'provider_mappings': [{'provider_instance': 'stream-one', 'provider_domain': 'stream', 'item_id': 'alias-42'}]})
                return self.answer({'uri': 'library://track/43', 'provider': 'library', 'item_id': '43', 'media_type': 'track'})
            if not record['applied']:
                return self.answer({'uri': 'library://track/1', 'item_id': '1', 'provider': 'library', 'favorite': False})
            if case in ('like_lost', 'like_503'):
                return self.answer({'uri': 'library://track/1', 'item_id': '1', 'provider': 'library', 'favorite': False})
            if case == 'like_read_failure': return self.answer({}, 503)
            return self.answer({'uri': 'library://track/1', 'item_id': '1', 'provider': 'fixture' if case == 'like_wrong_provider' else 'library', 'favorite': True})
        return self.answer({'unexpected': command}, 400)

@unittest.skipUnless(os.environ.get('OPENSTATION_ADB_SERIAL') and os.environ.get('ANDROID_SDK_ROOT'), 'explicit Android test runtime required')
class ProtocolEdgeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sdk = pathlib.Path(os.environ['ANDROID_SDK_ROOT'])
        cls.adb = [str(sdk/'platform-tools'/('adb.exe' if os.name == 'nt' else 'adb')), '-s', os.environ['OPENSTATION_ADB_SERIAL']]
        cls.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Fixture)
        cls.port = cls.server.server_port
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True); cls.thread.start()
        cls.remote = '/data/local/tmp/ma-protocol-edges-' + uuid.uuid4().hex + '.jar'
        jar = pathlib.Path(os.environ.get('OPENSTATION_MA_TEST_PLUGIN_JAR', str(ROOT/'plugin.jar')))
        subprocess.run(cls.adb+['reverse', f'tcp:{cls.port}', f'tcp:{cls.port}'], capture_output=True, check=True)
        subprocess.run(cls.adb+['push', str(jar), cls.remote], capture_output=True, check=True)

    @classmethod
    def tearDownClass(cls):
        subprocess.run(cls.adb+['reverse', '--remove', f'tcp:{cls.port}'], capture_output=True)
        subprocess.run(cls.adb+['shell', 'rm', cls.remote], capture_output=True)
        cls.server.shutdown(); cls.server.server_close(); cls.thread.join(timeout=2)

    def invoke(self, case, action='play_uri', args=None):
        route = '/' + case + '-run-' + uuid.uuid4().hex
        settings = {'api_url': f'http://127.0.0.1:{self.port}'+route, 'token': 'fixture-token', 'player_id': 'fixture-player'}
        if args is None: args = {'collection': True, 'shuffle': False}
        shell = 'CLASSPATH='+shlex.quote(self.remote)+' OPENSTATION_SETTINGS_JSON='+shlex.quote(json.dumps(settings))+' OPENSTATION_ARGS_JSON='+shlex.quote(json.dumps(args))+' /system/bin/app_process /system/bin MusicAssistantPlugin '+shlex.quote(action)
        started = time.monotonic()
        result = subprocess.run(self.adb+['shell', shell], capture_output=True, text=True, encoding='utf-8', timeout=30)
        data = json.loads(result.stdout.strip().splitlines()[-1])
        record = RECORDS.get(route, {'calls': [], 'counts': collections.Counter()})
        record['response'] = data; record['exitCode'] = result.returncode; record['case'] = case
        record['durationSeconds'] = time.monotonic() - started
        RECORDS[route] = record
        return data, record

    def test_shuffle_same_queue_confirmation(self):
        for case, args, expected, writes in [
            ('shuffle_off', {'toggle': True}, True, 1),
            ('shuffle_on', {'toggle': True}, False, 1),
            ('shuffle_off', {'enabled': True}, True, 1),
            ('shuffle_on', {'enabled': True}, True, 0),
        ]:
            with self.subTest(case=case, args=args):
                data, rec = self.invoke(case, 'shuffle', args)
                self.assertTrue(data['ok'] and data['confirmed'], data)
                self.assertIs(data['shuffle_enabled'], expected)
                calls = [c['args'] for c in rec['calls'] if c['command'] == 'player_queues/shuffle']
                self.assertEqual(calls, [{'queue_id':'fixture-player', 'shuffle_enabled':expected}] * writes)

    def test_shuffle_refuses_unknown_or_unconfirmed_result(self):
        for case, args, writes in [
            ('shuffle_unknown', {'toggle': True}, 0),
            ('shuffle_off', {}, 0),
            ('shuffle_off', {'toggle': True, 'enabled': False}, 0),
            ('shuffle_ignored', {'enabled': True}, 1),
            ('shuffle_other_queue', {'toggle': True}, 1),
        ]:
            with self.subTest(case=case, args=args):
                data, rec = self.invoke(case, 'shuffle', args)
                self.assertFalse(data['ok'] or data.get('confirmed', False), data)
                self.assertEqual(rec['counts']['player_queues/shuffle'], writes)

    def test_collection_pagination_deduplication_and_shuffle(self):
        for shuffle in (False, True):
            with self.subTest(shuffle=shuffle):
                data, record = self.invoke('collection_paginated', args={'collection': True, 'shuffle': shuffle})
                self.assertTrue(data['ok'] and data['confirmed']); self.assertEqual(data['collection_size'], 199)
                mutations = [x['args'] for x in record['calls'] if x['command']=='player_queues/play_media']
                self.assertEqual(len(mutations), 1); self.assertEqual(mutations[0]['media'], ['fixture://track/'+str(i) for i in range(199)])
                self.assertEqual(mutations[0]['shuffle'], shuffle); self.assertEqual(mutations[0]['option'], 'replace')
                pages = [x['args'] for x in record['calls'] if x['command']=='music/tracks/library_items']
                self.assertEqual([x['offset'] for x in pages], [0, 200])
                for page in pages:
                    self.assertEqual(page['reachable_via'], ['reachable']); self.assertEqual(page['limit'], 200)
                    self.assertTrue(page['summary']); self.assertNotIn('favorite', page)

    def test_collection_preflight_failure_never_mutates(self):
        for case, error, args in [
            ('collection_empty', 'collection_empty', None), ('collection_bad_item', 'missing_uri', None),
            ('collection_read_401', 'http_401', None), ('collection_too_large', 'collection_too_large', None),
            ('collection_missing_shuffle', 'invalid_shuffle', {'collection': True})]:
            with self.subTest(case=case):
                data, record = self.invoke(case, args=args)
                self.assertFalse(data['ok']); self.assertEqual(data['error'], error)
                self.assertFalse(data['retry_mutation']); self.assertEqual(record['counts']['player_queues/play_media'], 0)
                if case == 'collection_too_large': self.assertEqual(record['counts']['music/tracks/library_items'], 50)

    def test_collection_lost_response_does_not_repeat_launch(self):
        data, record = self.invoke('collection_lost')
        self.assertTrue(data['ok'] and data['confirmed'] and data['reconciled'])
        self.assertEqual(record['counts']['player_queues/play_media'], 1)

    def test_collection_exact_uri_confirms_without_alias_lookup(self):
        data, record = self.invoke('collection_exact')
        self.assertTrue(data['ok'] and data['confirmed'])
        self.assertEqual(record['counts']['player_queues/play_media'], 1)
        self.assertEqual(record['counts']['music/item_by_uri'], 0)

    def test_collection_explicit_instance_mapping_confirms(self):
        data, record = self.invoke('collection_mapping_alias')
        self.assertTrue(data['ok'] and data['confirmed'])
        self.assertEqual(record['counts']['player_queues/play_media'], 1)
        self.assertEqual(record['counts']['music/item_by_uri'], 0)
        launch = next(x['args'] for x in record['calls'] if x['command']=='player_queues/play_media')
        self.assertEqual(launch['media'], ['library://track/42'])

    def test_collection_summary_alias_resolves_canonical_read_only(self):
        data, record = self.invoke('collection_canonical_alias')
        self.assertTrue(data['ok'] and data['confirmed'])
        self.assertEqual(record['counts']['player_queues/play_media'], 1)
        reads = [x['args']['uri'] for x in record['calls'] if x['command']=='music/item_by_uri']
        self.assertEqual(reads, ['stream-one://track/alias-42'])

    def test_collection_bad_alias_evidence_never_confirms_or_retries(self):
        for case in ('collection_canonical_other', 'collection_canonical_failure', 'collection_same_id_other_provider'):
            with self.subTest(case=case):
                data, record = self.invoke(case)
                self.assertFalse(data['ok']); self.assertFalse(data['confirmed']); self.assertFalse(data['retry_mutation'])
                self.assertEqual(data['code'], 'outcome_unconfirmed')
                self.assertEqual(record['counts']['player_queues/play_media'], 1)
                self.assertGreater(record['counts']['music/item_by_uri'], 0)
                if case != 'collection_canonical_failure': self.assertEqual(record['counts']['music/item_by_uri'], 1)

    def test_collection_unchanged_requested_track_is_not_confirmation(self):
        data, record = self.invoke('collection_unchanged')
        self.assertFalse(data['ok']); self.assertFalse(data['confirmed']); self.assertFalse(data['retry_mutation'])
        self.assertEqual(data['code'], 'outcome_unconfirmed')
        self.assertEqual(record['counts']['player_queues/play_media'], 1)
        self.assertEqual(record['counts']['music/item_by_uri'], 0)

    def test_collection_slow_alias_lookup_stays_within_verification_budget(self):
        data, record = self.invoke('collection_canonical_slow')
        self.assertFalse(data['ok']); self.assertFalse(data['confirmed']); self.assertFalse(data['retry_mutation'])
        self.assertEqual(data['code'], 'outcome_unconfirmed')
        self.assertEqual(record['counts']['player_queues/play_media'], 1)
        self.assertGreater(record['counts']['music/item_by_uri'], 0)
        self.assertLess(record['durationSeconds'], 10, 'Alias lookup must share the 5s verification deadline, not consume the full action budget per request')

    def test_collection_different_queue_not_confirmed(self):
        data, record = self.invoke('collection_wrong_queue')
        self.assertFalse(data['ok']); self.assertFalse(data['confirmed']); self.assertFalse(data['retry_mutation'])
        self.assertEqual(record['counts']['player_queues/play_media'], 1)

    def test_collection_unrelated_track_not_confirmation(self):
        data, record = self.invoke('collection_unrelated_track')
        self.assertFalse(data.get('confirmed', False), 'An unrelated automatic track transition must not prove requested collection playback')
        self.assertEqual(record['counts']['player_queues/play_media'], 1)

    def test_favorite_lost_replies_are_uncertain_not_retried(self):
        for case in ('like_lost', 'like_503'):
            with self.subTest(case=case):
                data, record = self.invoke(case, 'like', {})
                self.assertFalse(data['ok']); self.assertFalse(data.get('confirmed', False)); self.assertFalse(data['retry_mutation'])
                self.assertEqual(record['counts']['music/favorites/add_item'], 1)

    def test_favorite_wrong_provider_not_confirmed(self):
        data, record = self.invoke('like_wrong_provider', 'like', {})
        self.assertFalse(data['ok']); self.assertFalse(data['confirmed']); self.assertEqual(data['code'], 'favorite_not_confirmed')
        self.assertEqual(record['counts']['music/favorites/add_item'], 1)

    def test_favorite_keeps_original_identity_after_queue_changes(self):
        data, record = self.invoke('like_track_changed', 'like', {})
        self.assertTrue(data['ok'] and data['confirmed']); self.assertEqual(data['uri'], 'fixture://track/original')
        reads = [x['args']['uri'] for x in record['calls'] if x['command']=='music/item_by_uri']
        self.assertEqual(reads, ['fixture://track/original'] * 2); self.assertEqual(record['counts']['music/favorites/add_item'], 1)

    def test_favorite_read_failure_does_not_repeat_mutation(self):
        data, record = self.invoke('like_read_failure', 'like', {})
        self.assertFalse(data['ok']); self.assertFalse(data.get('confirmed', False)); self.assertFalse(data['retry_mutation'])
        self.assertEqual(record['counts']['music/favorites/add_item'], 1)

    def test_favorite_auth_denied_no_readback_or_retry(self):
        data, record = self.invoke('like_denied', 'like', {})
        self.assertFalse(data['ok']); self.assertEqual(data['error'], 'http_401'); self.assertFalse(data['retry_mutation'])
        self.assertEqual(record['counts']['music/favorites/add_item'], 1); self.assertEqual(record['counts']['music/item_by_uri'], 1)

if __name__ == '__main__': unittest.main()
