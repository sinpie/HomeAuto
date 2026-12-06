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


if __name__ == '__main__':
    unittest.main()
