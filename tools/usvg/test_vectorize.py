#!/usr/bin/env python3
"""Tests for the parts of vectorize.py that need no model: the pad geometry (against
PIL itself), the viewBox crop, and the repair of outputs cut off by the token limit.
Run: python3 tools/usvg/test_vectorize.py"""
import os
import random
import sys
import unittest
from xml.etree import ElementTree

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vectorize as V  # noqa: E402


class PadBox(unittest.TestCase):
    def test_matches_pil(self):
        try:
            from PIL import Image, ImageOps
        except ImportError:
            self.skipTest("PIL not installed")
        rnd = random.Random(5)
        sizes = [(960, 540), (540, 960), (2048, 2048), (1, 7), (7, 1), (1023, 1024), (3000, 2000)]
        sizes += [(rnd.randint(1, 4000), rnd.randint(1, 4000)) for _ in range(40)]
        for w, h in sizes:
            # paint the image white on the grey pad; its box is where the white is
            im = Image.new("RGB", (w, h), (255, 255, 255))
            p = ImageOps.pad(im, (V.PAD, V.PAD), method=Image.Resampling.NEAREST, color=V.PAD_COLOR)
            bbox = p.convert("L").point(lambda v: 255 if v > 200 else 0).getbbox()
            x, y, cw, ch = V.pad_box(w, h)
            self.assertEqual(bbox, (x, y, x + cw, y + ch), (w, h))


class Crop(unittest.TestCase):
    def test_wide_image(self):
        svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024" width="1024"><rect width="5" height="5"/></svg>'
        out = V.crop_to_image(svg, 1920, 1080)
        root = ElementTree.fromstring(out)
        self.assertEqual(root.get("width"), "1920")
        self.assertEqual(root.get("height"), "1080")
        # 1920x1080 pads to a 2048x1152 box at y=448: 448/2048*1024 = 224, 1152/2048*1024 = 576
        self.assertEqual(root.get("viewBox"), "0 224 1024 576")
        self.assertEqual(root.get("data-b1u-padded-viewbox"), "0 0 1024 1024")
        self.assertIn("<rect", out)

    def test_no_viewbox_uses_size(self):
        svg = "<svg width='2048' height='2048'><path d='M0 0'/></svg>"
        root = ElementTree.fromstring(V.crop_to_image(svg, 500, 1000))
        # 500x1000 -> 1024x2048 at x=512
        self.assertEqual(root.get("viewBox"), "512 0 1024 2048")
        self.assertEqual(root.get("xmlns") or root.tag, "{http://www.w3.org/2000/svg}svg")

    def test_idempotent_attrs(self):
        svg = '<svg viewBox="0 0 2048 2048" preserveAspectRatio="none"/>'
        out = V.crop_to_image(svg, 2048, 2048)
        self.assertEqual(out.count("preserveAspectRatio"), 1)
        self.assertIn('viewBox="0 0 2048 2048"', out)


class Extract(unittest.TestCase):
    def test_complete(self):
        raw = "junk <svg viewBox='0 0 4 4'><rect width='4' height='4'/></svg> tail"
        svg, complete, repaired = V.extract_svg(raw)
        self.assertTrue(complete)
        self.assertFalse(repaired)
        self.assertTrue(svg.startswith("<svg") and svg.endswith("</svg>"))

    def test_truncated_mid_attribute(self):
        raw = "<svg viewBox='0 0 9 9'><g fill='red'><path d='M0 0h4v4z'/><path d='M1 1 L 3"
        svg, complete, repaired = V.extract_svg(raw)
        self.assertFalse(complete)
        self.assertTrue(repaired)
        root = ElementTree.fromstring(svg)
        self.assertEqual(len(list(root.iter("path"))), 1)
        self.assertTrue(svg.endswith("</g></svg>"))

    def test_truncated_in_style(self):
        raw = "<svg><style><![CDATA[ .a{fill:red} ]]></style><circle r='2'/><circle r="
        svg, complete, repaired = V.extract_svg(raw)
        self.assertTrue(repaired)
        self.assertEqual(len(list(ElementTree.fromstring(svg).iter("circle"))), 1)

    def test_nothing(self):
        self.assertEqual(V.extract_svg("no svg here")[0], None)


class Check(unittest.TestCase):
    def test_missing_dir(self):
        info = V.check("/nonexistent/model/dir")
        self.assertFalse(info["ok"])
        self.assertTrue(any("weights" in m for m in info["missing"]))


if __name__ == "__main__":
    unittest.main(verbosity=1)
