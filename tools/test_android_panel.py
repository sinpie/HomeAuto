import tempfile
import unittest
from pathlib import Path

import android_panel


class ConfigTest(unittest.TestCase):
    def test_parse_and_lines(self):
        text = '\n'.join([
            '#define WALLPAD_EW11_HOST "10.0.0.5"  // comment',
            '#define WALLPAD_EW11_PORT 8899',
            '#define WEATHER_PLACE "어딘가"',
            '#define WEATHER_LAT 37.5f',
            '#define WEATHER_LON 127.25f',
            '#define LANCAP_KEY ""',
            '#define LANCAP_BEACON_PORT 8892',
        ])
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'local_config.h'
            p.write_text(text, encoding='utf-8')
            values = android_panel.read_local_config(p)
        self.assertEqual(values['WEATHER_LAT'], '37.5')
        lines = android_panel.config_lines(values)
        self.assertEqual(lines, ['CONFIG|ew11|10.0.0.5|8899', 'CONFIG|place|어딘가|37.5|127.25'])   # empty key not pushed


class PublishTest(unittest.TestCase):
    def test_release_apk_and_command(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'output-metadata.json').write_text(
                '{"elements": [{"versionCode": 29951427, "versionName": "2026-12-12 23.27", "outputFile": "app-release.apk"}]}', encoding='utf-8')
            apk, code, name = android_panel.release_apk(Path(d))
        cmd = android_panel.publish_command('10.0.0.2', 'k', apk, code, name)
        self.assertTrue(Path(cmd[1]).name == 'padota_put.py')
        self.assertEqual(cmd[2:-1], ['--host', '10.0.0.2', '--key', 'k', '--target', 'tab', '--build', '29951427', '--name', '2026-12-12 23.27'])
        self.assertEqual(Path(cmd[-1]).name, 'app-release.apk')


if __name__ == '__main__':
    unittest.main()
