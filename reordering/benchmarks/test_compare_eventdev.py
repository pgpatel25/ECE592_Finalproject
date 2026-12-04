import unittest
from compare_eventdev import parse_log, compare


class BenchmarkTests(unittest.TestCase):
    def test_log_requires_real_latency_and_exact_count(self):
        text = ('driver : dlb2_event\n1.000 mpps avg 1.000 mpps\n'
                'Worker 0 packets: a\nResult: \x1b[32mSuccess\x1b[0m')
        self.assertEqual(parse_log(text, 'dlb', 'throughput', 10)['completed'], 10)
        with self.assertRaises(ValueError):
            parse_log(text, 'dlb', 'latency', 10)
        with self.assertRaises(ValueError):
            parse_log(text, 'software', 'throughput', 10)
        with self.assertRaises(ValueError):
            parse_log(text, 'dlb', 'throughput', 11)

    def test_correctness_accepts_success_but_rejects_failure(self):
        text = 'driver : dlb2_event\nResult: Success'
        self.assertEqual(parse_log(text, 'dlb', 'correctness', 100)['completed'], 100)
        for bad in ['driver : dlb2_event\nResult: Failed',
                    'driver : dlb2_event\nfailed to setup queue0',
                    'driver : event_sw\nResult: Success',
                    'driver : dlb2_event\nerror: seqn mismatch\nResult: Success']:
            with self.assertRaises(ValueError):
                parse_log(bad, 'dlb', 'correctness', 100)

    def test_paired_results_and_short_runs(self):
        rows = [dict(mode='latency', repetition=i, backend=b, samples=10,
                     forward_latency_us=value)
                for i in range(7) for b, value in [('software', 10), ('dlb', 5)]]
        result = compare(rows, 'latency', 'forward_latency_us')
        self.assertEqual(result['verdict'], 'DLB lower')
        self.assertAlmostEqual(result['dlb_over_software'], .5)
        for row in rows:
            row['samples'] = 1
        self.assertTrue(compare(rows, 'latency', 'forward_latency_us')['verdict'].startswith('inconclusive'))


if __name__ == '__main__':
    unittest.main()
