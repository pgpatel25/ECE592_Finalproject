import subprocess
from pathlib import Path
import unittest

class HistogramTest(unittest.TestCase):
    def test_actual_c_histogram(self):
        binary=Path(__file__).resolve().parent/'build/arrival'
        result=subprocess.run([str(binary),'--selftest'],capture_output=True,text=True)
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertIn('Histogram self-test passed',result.stdout)

if __name__=='__main__':unittest.main()
