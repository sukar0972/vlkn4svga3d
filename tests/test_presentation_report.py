import unittest
from scripts.graphics import presentation_report as report


class PresentationTests(unittest.TestCase):
    def setUp(self):
        self.base = {"conditions": {"host": "lab"}, "ns": dict.fromkeys(report.SCENES, 100)}
        self.current = {"conditions": self.base["conditions"], "ns": self.base["ns"].copy()}

    def test_threshold(self):
        self.current["ns"]["full"] = 115
        self.assertEqual(report.compare(self.current, self.base), [])
        self.current["ns"]["full"] = 116
        self.assertEqual(report.compare(self.current, self.base), ["full"])

    def test_mismatched_device_conditions(self):
        self.current["conditions"] = {"host": "other"}
        with self.assertRaises(ValueError):
            report.compare(self.current, self.base)

    def test_invalid_baseline(self):
        self.base["ns"]["small"] = float("nan")
        with self.assertRaises(ValueError):
            report.compare(self.current, self.base)
        del self.base["ns"]["small"]
        with self.assertRaises(ValueError):
            report.compare(self.current, self.base)

    def test_median_ignores_outlier(self):
        runs = [{name: {"ns_per_present": v, "ns_per_define": v * 2}
                 for name in report.SCENES} for v in (1, 4, 3, 2, 100)]
        self.assertEqual(report.medians(runs)["full"], 3)
        self.assertEqual(report.medians(runs)["identical_shader"], 6)
