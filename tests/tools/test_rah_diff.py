"""Stdlib comparator tests; no editor or build is needed."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
import rah_diff as diff


SCENE = '''[gd_scene load_steps=4 format=3 uid="uid://newscene"]

[ext_resource type="Texture2D" uid="uid://texture" path="res://icon.svg" id="1_abc"]
[ext_resource type="Script" path="res://actor.gd" id="2_def"]
[sub_resource type="RectangleShape2D" id="RectangleShape2D_random"]
size = Vector2(3, 4)
[node name="Root" type="Sprite2D"]
texture = ExtResource("1_abc")
script = ExtResource("2_def")
metadata/shape = SubResource("RectangleShape2D_random")
'''


class NormalizerTests(unittest.TestCase):
    def test_ids_and_references_renumber_in_appearance_order(self):
        result = diff.normalize_tscn(SCENE)
        self.assertIn('uid="<new-uid-1>"', result)
        self.assertIn('uid="<new-uid-2>"', result)
        self.assertIn('id="1_<e-1>"', result)
        self.assertIn('ExtResource("2_<e-2>")', result)
        self.assertIn('SubResource("RectangleShape2D_<s-1>")', result)
        self.assertNotIn('_random', result)
        self.assertIn('load_steps=4', result)

    def test_idempotence_and_crlf(self):
        normalized = diff.normalize_tscn(SCENE.replace('\n', '\r\n').encode())
        self.assertNotIn('\r', normalized)
        self.assertEqual(normalized, diff.normalize_tscn(normalized))

    def test_original_ids_remain_literal(self):
        self.assertEqual(SCENE, diff.normalize_tscn(SCENE, SCENE.encode()))
        changed = SCENE.replace('id="2_def"', 'id="2_new"').replace('ExtResource("2_def")', 'ExtResource("2_new")')
        result = diff.normalize_tscn(changed, SCENE)
        self.assertIn('id="1_abc"', result)
        self.assertIn('id="2_<e-1>"', result)
        self.assertIn('uid="uid://newscene"', result)

    def test_random_suffixes_fail_raw_comparison(self):
        other = SCENE.replace('_abc', '_other').replace('_def', '_again').replace('_random', '_new')
        other = other.replace('uid://newscene', 'uid://different').replace('uid://texture', 'uid://other')
        self.assertFalse(diff.compare_text(SCENE, other).ok)
        self.assertEqual(diff.normalize_tscn(SCENE), diff.normalize_tscn(other))

    def test_raw_line_endings_differ(self):
        self.assertFalse(diff.compare_text(SCENE, SCENE.replace("\n", "\r\n")).ok)

    def test_real_property_difference_survives(self):
        result = diff.compare_text(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(3, 5)'))
        self.assertFalse(result.ok)
        self.assertIn('-size = Vector2(3, 4)', result.unified_diff)
        self.assertIn('+size = Vector2(3, 5)', result.unified_diff)

    def test_counts_and_external_numeric_prefix_are_significant(self):
        self.assertFalse(diff.compare_text(SCENE, SCENE.replace('load_steps=4', 'load_steps=5')).ok)
        self.assertFalse(diff.compare_text(SCENE, SCENE.replace('1_abc', '9_abc')).ok)

    def test_numeric_external_ids_are_not_random_suffixes(self):
        text = '[ext_resource type="Script" path="res://a.gd" id="1"]\n'
        self.assertEqual(text, diff.normalize_tscn(text))

    def test_strings_comments_and_other_uids_are_untouched(self):
        extra = ('; ExtResource("1_abc")\n'
                 'text = "ExtResource(\\"1_abc\\") and uid=\\"uid://literal\\""\n'
                 'metadata/uid = "uid://literal"\n')
        self.assertTrue(diff.normalize_tscn(SCENE + extra).endswith(extra))

    def test_multiline_string_is_not_a_resource_declaration(self):
        text = 'text = "line one\n[sub_resource type=\\"Fake\\" id=\\"Fake_secret\\"]\nline three"\n'
        self.assertEqual(text, diff.normalize_tscn(text))

    def test_cross_file_uid_sequence_and_shared_references(self):
        files = {'res://b.tscn': '[gd_scene uid="uid://b"]\n[ext_resource uid="uid://a"]\n',
                 'res://a.tscn': '[gd_scene uid="uid://a"]\n'}
        result = diff.normalize_files(files)
        self.assertIn('<new-uid-1>', result['res://a.tscn'])
        self.assertIn('uid="<new-uid-2>"', result['res://b.tscn'])
        self.assertIn('uid="<new-uid-1>"', result['res://b.tscn'])
        self.assertEqual(result, diff.normalize_files(result))
        preserved = diff.normalize_files(files, {'res://a.tscn': files['res://a.tscn']})
        self.assertIn('uid="uid://a"', preserved['res://b.tscn'])

    def test_final_newline_difference_is_not_lost(self):
        result = diff.compare_text(SCENE, SCENE.rstrip('\n'))
        self.assertFalse(result.ok)
        self.assertIn('No newline at end of file', result.unified_diff)


class StructuralTests(unittest.TestCase):
    def test_json_pointer_escaping_and_stable_key_order(self):
        changes = diff.structural_diff({'z': 1, 'a/b~c': [1, 2]}, {'z': 2, 'a/b~c': [1, 3]})
        self.assertEqual(['/a~1b~0c/1', '/z'], [d.pointer for d in changes])
        self.assertEqual((2, 3), (changes[0].before, changes[0].after))

    def test_add_remove_null_and_root_type(self):
        changes = diff.structural_diff({'gone': None}, {'new': None})
        self.assertEqual([('/gone', 'removed'), ('/new', 'added')], [(d.pointer, d.kind) for d in changes])
        self.assertEqual('', diff.structural_diff(False, 0)[0].pointer)
        self.assertEqual('/1', diff.structural_diff([0], [0, 1])[0].pointer)
        self.assertEqual('removed', diff.structural_diff([0, 1], [0])[0].kind)

    def test_dictionary_order_ignored_but_array_order_preserved(self):
        self.assertEqual([], diff.structural_diff({'a': 1, 'b': 2}, {'b': 2, 'a': 1}))
        self.assertTrue(diff.structural_diff([1, 2], [2, 1]))


class ExpectedDifferenceTests(unittest.TestCase):
    def load(self, text, **kwargs):
        with tempfile.TemporaryDirectory() as folder:
            config = Path(folder) / 'expected.cfg'
            config.write_text(text, encoding='utf-8')
            return diff.load_expected_differences(config, **kwargs)

    def test_empty_config(self):
        self.assertEqual([], self.load('# No accepted differences.\n'))

    def test_both_changed_lines_must_match(self):
        entries = self.load('D1 | plain-* | res://*.tscn | ^[+-]size = Vector2\\(3, (4|5)\\)$\n')
        args = dict(case='plain-rename', file='res://plain.tscn', expected=entries)
        result = diff.compare_text(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(3, 5)'), **args)
        self.assertTrue(result.ok)
        self.assertEqual({'D1'}, result.matched_ids)
        self.assertEqual(set(), result.unused_ids)
        result = diff.compare_text(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(3, 6)'), **args)
        self.assertFalse(result.ok)
        self.assertEqual(1, len(result.unexpected_lines))

    def test_case_file_scopes_and_unused_entries(self):
        entries = self.load('D1 | plain-* | res://plain.tscn | ^[+-]size\n')
        for case, file in [('other', 'res://plain.tscn'), ('plain-a', 'res://other.tscn')]:
            result = diff.compare_text(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(9, 9)'),
                                       case=case, file=file, expected=entries)
            self.assertFalse(result.ok)
            self.assertEqual({'D1'}, result.unused_ids)

    def test_structural_rules_match_pointer_not_value(self):
        entries = self.load('D1 | * | res://* | ^/nodes/0/value$\nD2 | * | res://* | harmless\n')
        result = diff.compare_structures({'nodes': [{'value': 1}], 'other': 'harmless'},
                                         {'nodes': [{'value': 2}], 'other': 'also harmless'}, expected=entries)
        self.assertFalse(result.ok)
        self.assertEqual(['/other'], [d.pointer for d in result.unexpected_structural])
        self.assertEqual({'D1'}, result.matched_ids)
        self.assertEqual({'D2'}, result.unused_ids)

    def test_combined_comparison_requires_both_channels(self):
        entries = self.load('D1 | * | res://* | ^[+-]size\n')
        result = diff.compare(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(3, 5)'),
                              before_dump={'size': 4}, after_dump={'size': 5}, expected=entries)
        self.assertFalse(result.ok)
        self.assertEqual([], result.unexpected_lines)
        self.assertEqual('/size', result.unexpected_structural[0].pointer)

    def test_e20_is_log_only_exactly_scoped_and_stock_only(self):
        entries = diff.load_expected_differences()
        for cid in ('cyclic-instance-self-refused', 'cyclic-instance-ancestor-refused'):
            golden = json.loads((REPO / 'tests/differential/golden' / cid / 'result.json').read_text())
            lines = golden['log']
            args = dict(case=cid, file=golden['scene'], expected=entries)
            result = diff.compare_logs(lines, [], **args)
            self.assertTrue(result.ok)
            self.assertEqual({'E20'}, result.matched_ids)
            self.assertEqual(1, len(result.matched_entries))
            self.assertFalse(diff.compare_logs([], lines, **args).ok)
            self.assertFalse(diff.compare_text('\n'.join(lines) + '\n', '', **args).ok)
            for after in ([lines[0]] * 2, lines[::-1], ['ERROR: unexpected'], [lines[0].replace('CanvasItem', 'Canvas')]):
                self.assertFalse(diff.compare_logs(lines, after, **args).ok)
            for case, file in (('plain-add-node', golden['scene']), (cid, 'res://plain.tscn')):
                self.assertFalse(diff.compare_logs(lines, [], case=case, file=file, expected=entries).ok)
            equal = diff.compare_logs(lines, lines, **args)
            self.assertTrue(equal.ok)
            self.assertFalse(equal.matched_entries)
        file_rule = self.load('D1 | * | res://* | ^-WARNING: known$\n')
        self.assertFalse(diff.compare_logs(['WARNING: known'], [], case='any', file='res://plain.tscn', expected=file_rule).ok)
        pointer_rule = self.load('D1 | * | log:res://plain.tscn | ^/value$\n')
        self.assertFalse(diff.compare_structures({'value': 1}, {'value': 2}, file='res://plain.tscn', expected=pointer_rule).ok)

    def test_malformed_rules_and_unknown_ids_fail_closed(self):
        for text in ['D1 | * | *', 'D1 | * | * | [', 'D1 | * | * | ', 'D1 | * | log: | x', 'D1 | * | log:scene.tscn | x']:
            with self.assertRaises(ValueError):
                self.load(text)
        with self.assertRaises(ValueError):
            self.load('D1 | * | * | anything', known_ids=['D2'])
        self.assertEqual('D1', self.load('D1 | * | * | a|b', known_ids=['D1'])[0].id)


class CLITests(unittest.TestCase):
    def run_cli(self, a, b, *, suffix='.tscn', extra=()):
        with tempfile.TemporaryDirectory() as folder:
            before, after = Path(folder) / ('before' + suffix), Path(folder) / ('after' + suffix)
            before.write_text(a, encoding='utf-8')
            after.write_text(b, encoding='utf-8')
            return subprocess.run([sys.executable, str(REPO / 'tools/rah_diff.py'), 'compare',
                                   str(before), str(after), '--case', 'plain-test', *extra],
                                  capture_output=True, text=True, timeout=10)

    def test_equal_exit_zero(self):
        result = self.run_cli(SCENE, SCENE)
        self.assertEqual(0, result.returncode, result.stderr)

    def test_difference_exit_one_and_safe_diff_labels(self):
        result = self.run_cli(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(4, 4)'))
        self.assertEqual(1, result.returncode)
        self.assertTrue(result.stdout.startswith('--- res://scene.tscn\n+++ res://scene.tscn\n'))
        self.assertNotIn(tempfile.gettempdir(), result.stdout + result.stderr)

    def test_json_pointer_output_and_exit_one(self):
        result = self.run_cli('{"a/b": 1}', '{"a/b": 2}', suffix='.json')
        self.assertEqual(1, result.returncode)
        self.assertEqual('/a~1b', json.loads(result.stdout.splitlines()[0])['pointer'])

    def test_invalid_input_exit_two_without_disclosure(self):
        result = self.run_cli('{bad', '{}', suffix='.json')
        self.assertEqual(2, result.returncode)
        self.assertNotIn(tempfile.gettempdir(), result.stderr)
        result = self.run_cli(SCENE, SCENE, extra=('--expected', 'missing-expected-file.cfg'))
        self.assertEqual(2, result.returncode)

    def test_expected_difference_exit_zero(self):
        with tempfile.TemporaryDirectory() as folder:
            rules = Path(folder) / 'expected.cfg'
            rules.write_text('D1 | plain-* | res://* | ^[+-]size\n', encoding='utf-8')
            result = self.run_cli(SCENE, SCENE.replace('Vector2(3, 4)', 'Vector2(5, 6)'),
                                  extra=('--expected', str(rules)))
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertIn('expected difference matched: D1', result.stdout)

    def test_non_project_input_paths_are_rejected_not_redacted_to_equality(self):
        machine_path = chr(88) + ':' + chr(92) + 'private' + chr(92) + 'asset'
        result = self.run_cli(json.dumps({'value': machine_path}), '{}', suffix='.json')
        self.assertEqual(2, result.returncode)
        self.assertNotIn('private', result.stdout + result.stderr)

    def test_relative_nodepaths_are_safe_but_absolute_filesystem_paths_are_not(self):
        self.assertTrue(diff.compare_structures({'path': 'NodePath("../Target")'},
                                                {'path': 'NodePath("../Target")'}).ok)
        with self.assertRaises(ValueError):
            diff.compare_structures({'path': chr(47) + 'opt/private'}, {})


class CaseTableTests(unittest.TestCase):
    def test_case_table_is_well_formed_and_fixtures_exist(self):
        table = json.loads((REPO / 'tests/differential/cases.json').read_text(encoding='utf-8'))
        self.assertEqual(1, table['schema_version'])
        fixture = REPO / table['fixture']
        cases = table['cases']
        self.assertEqual(len(cases), len({case['id'] for case in cases}))
        self.assertGreaterEqual(len(cases), 45)
        required = {'add': {'parent', 'type', 'name', 'save'},
                    'instance': {'parent', 'paths', 'index', 'save'},
                    'rename': {'node', 'name', 'save'},
                    'reparent': {'nodes', 'new_parent', 'index', 'keep_global_transform', 'save'},
                    'delete': {'nodes', 'delete_animation_tracks', 'save'}}
        scene_ops = {'duplicate': ({'nodes'}, set()),
                     'change_type': ({'nodes', 'type'}, set()),
                     'save_branch': ({'node', 'path'}, {'overwrite', 'reset_position', 'reset_rotation', 'reset_scale'}),
                     'attach_script': ({'nodes'}, {'script', 'new_script', 'inherits', 'template'}),
                     'detach_script': ({'nodes'}, set())}
        file_ops = {'file_move': ({'paths', 'to'}, {'overwrite', 'create_folder'}),
                    'file_rename': ({'path', 'name'}, set()),
                    'file_duplicate': ({'path', 'to'}, set()),
                    'file_delete': ({'paths'}, {'force'})}
        animation_ops = {'animation_key_insert': ({'player', 'animation', 'nodes', 'property', 'time'}, {'reset', 'bezier', 'overwrite'}),
                         'animation_key_delete': ({'player', 'animation', 'keys'}, set()),
                         'animation_key_move': ({'player', 'animation', 'keys', 'offset'}, {'overwrite'})}
        art_ops = {'sprite_art_create_sibling': ({'node', 'kind'}, {'simplification', 'shrink', 'grow'}),
                   'sprite_art_convert': ({'node', 'kind'}, {'simplification', 'shrink', 'grow'}),
                   'sprite_frames_add_from_sheet': ({'node', 'animation', 'sheet', 'h', 'v'},
                                                    {'frame_size', 'separation', 'offset', 'cells', 'order'}),
                   'sprite_frames_animation_add': ({'node', 'name'}, set()),
                   'sprite_frames_animation_set': ({'node', 'animation'}, {'fps', 'loop'})}
        tile_ops = {'tileset_atlas_add': ({'path', 'texture'}, {'sub_resource'}),
                    'tileset_atlas_set_property': ({'path', 'source', 'property', 'value'}, {'sub_resource'}),
                    'tileset_tiles_auto': ({'path', 'source', 'mode'}, {'sub_resource'}),
                    'tileset_tiles_create': ({'path', 'source', 'tiles'}, {'sub_resource'}),
                    'tileset_tiles_remove': ({'path', 'source', 'tiles'}, {'sub_resource'}),
                    'tileset_alternative_create': ({'path', 'source', 'atlas_coords'}, {'sub_resource'}),
                    'tilemap_paint': ({'node', 'tool', 'points'}, {'tiles', 'pattern', 'erase', 'transform', 'random', 'scattering', 'seed', 'contiguous'}),
                    'tilemap_paint_terrain': ({'node', 'tool', 'points', 'terrain_set'}, {'terrain', 'mode', 'tile', 'erase', 'contiguous', 'seed'})}
        for case in cases:
            with self.subTest(case=case['id']):
                own = REPO / case.get('fixture', table['fixture'])
                if case['operation'] in file_ops:
                    # File operations name their own fixture; the scene to open first is optional.
                    self.assertEqual('tests/fixtures/files', case['fixture'])
                    self.assertTrue(case['scene'] == '' or (own / case['scene'][6:]).is_file())
                    mandatory, optional = file_ops[case['operation']]
                    self.assertLessEqual(mandatory, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional)
                    self.assertFalse(case['undo_redo'])
                    self.assertIn(case['expected'], ('ok', 'conflict', 'bad_argument', 'bad_path', 'not_found'))
                    if case['expected'] != 'ok':
                        self.assertIn('expected_reason', case)
                    continue
                self.assertTrue(case['scene'].startswith('res://'))
                self.assertTrue((own / case['scene'][6:]).is_file())
                if case.get('tier0'):
                    fields = {
                        'set_property': ({'node', 'property', 'value'}, set()),
                        'resource_set_property': ({'path', 'property', 'value'}, {'sub_resource'}),
                        'resource_create': ({'path', 'class'}, {'properties', 'overwrite'}),
                        'import_set_options': ({'path', 'options'}, {'importer'}),
                    }
                    mandatory, optional = fields[case['operation']]
                    self.assertLessEqual(mandatory, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional)
                elif case['operation'] in animation_ops:
                    mandatory, optional = animation_ops[case['operation']]
                    self.assertLessEqual(mandatory | {'save'}, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional | {'save'})
                elif case['operation'] in art_ops:
                    # Sprite art and sheets have their own imported-asset fixture (tests/fixtures/art2d).
                    self.assertEqual('tests/fixtures/art2d', case['fixture'])
                    mandatory, optional = art_ops[case['operation']]
                    self.assertLessEqual(mandatory | {'save'}, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional | {'save'})
                elif case['operation'] in tile_ops:
                    # TileSet atlas commands and brushes have their own imported-asset fixture (tests/fixtures/tiles).
                    self.assertEqual('tests/fixtures/tiles', case['fixture'])
                    mandatory, optional = tile_ops[case['operation']]
                    self.assertLessEqual(mandatory | {'save'}, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional | {'save'})
                elif case['operation'] in scene_ops:
                    mandatory, optional = scene_ops[case['operation']]
                    self.assertLessEqual(mandatory | {'save'}, set(case['arguments']))
                    self.assertLessEqual(set(case['arguments']), mandatory | optional | {'save'})
                else:
                    self.assertEqual(required[case['operation']], set(case['arguments']))
                self.assertIn(case['expected'], ('ok', 'not_editable', 'conflict', 'bad_argument', 'bad_path', 'not_found', 'unsupported'))
                if case['expected'] != 'ok':
                    self.assertIn('expected_reason', case)
                for path in case['arguments'].get('paths', []):
                    self.assertTrue((fixture / path[6:]).is_file())
        refused = next(case for case in cases if case['id'] == 'inherited-delete-root-refused')
        self.assertEqual('not_editable', refused['expected'])
        self.assertFalse(refused['undo_redo'])


if __name__ == '__main__':
    unittest.main()
