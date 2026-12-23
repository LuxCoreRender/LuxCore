# SPDX-FileCopyrightText: 2026 Authors (see AUTHORS.txt)
#
# SPDX-License-Identifier: Apache-2.0

from array import array
import math
import time
import unittest

import pyluxcore


class SphereLightPenumbra(unittest.TestCase):
    def test_SmallAngle_PATHCPU(self):
        radius, height, blocker_height = .001, 20., 2.
        width, rows = 64, 16
        # Half-width of the shadow transition projected onto the receiver.
        penumbra = radius * blocker_height / (height - blocker_height)
        half_width = 2.2 * penumbra
        half_height = half_width * rows / width

        scene = pyluxcore.Scene()
        triangles = [(0, 1, 2), (0, 2, 3)]
        scene.DefineMesh("receiver",
                         [(-.7, -.7, 0), (.7, -.7, 0), (.7, .7, 0), (-.7, .7, 0)],
                         triangles, None, None, None, None)
        scene.DefineMesh("knife",
                         [(-.05, -.5, blocker_height), (0, -.5, blocker_height),
                          (0, .5, blocker_height), (-.05, .5, blocker_height)],
                         triangles, None, None, None, None)
        scene.Parse(pyluxcore.Properties().SetFromString(f"""
            scene.camera.type = orthographic
            scene.camera.lookat.orig = 0 0 .75
            scene.camera.lookat.target = 0 0 0
            scene.camera.up = 0 1 0
            scene.camera.screenwindow = {-half_width} {half_width} {-half_height} {half_height}
            scene.camera.cliphither = .001
            scene.materials.floor.type = matte
            scene.materials.floor.kd = .46 .46 .46
            scene.objects.floor.material = floor
            scene.objects.floor.shape = receiver
            scene.materials.blocker.type = matte
            scene.materials.blocker.kd = 0 0 0
            scene.objects.blocker.material = blocker
            scene.objects.blocker.shape = knife
            scene.lights.emitter.type = sphere
            scene.lights.emitter.position = 0 0 {height}
            scene.lights.emitter.radius = {radius}
            scene.lights.emitter.gain = 50 50 50
        """))
        config = pyluxcore.RenderConfig(pyluxcore.Properties().SetFromString(f"""
            renderengine.type = PATHCPU
            renderengine.seed = 71
            native.threads.count = 1
            sampler.type = SOBOL
            sampler.sobol.adaptive.strength = 0
            batch.haltspp = 64
            film.width = {width}
            film.height = {rows}
            film.filter.type = NONE
            film.opencl.enable = 0
            path.pathdepth.total = 3
            path.pathdepth.diffuse = 2
        """), scene)
        session = pyluxcore.RenderSession(config)
        session.Start()
        try:
            deadline = time.monotonic() + 30
            while not session.HasDone():
                self.assertLess(time.monotonic(), deadline, "Sphere-light render did not reach its halt condition")
                time.sleep(.025)
                session.UpdateStats()
        finally:
            session.Stop()

        film = session.GetFilm()
        rgb = array("f", [0.]) * (3 * width * rows)
        film.GetOutputFloat(pyluxcore.FilmOutputType.RGB, rgb)
        self.assertTrue(all(math.isfinite(value) for value in rgb))
        profile = [sum(rgb[3 * (y * width + x)] for y in range(rows)) / rows
                   for x in range(width)]
        lit = sum(profile[-8:]) / 8
        expected_lit = .46 * 50 / (4 * math.pi ** 2 * height ** 2)
        self.assertAlmostEqual(lit / expected_lit, 1., delta=.01)

        # Fraction of a uniformly lit disk visible on either side of the
        # edge, integrated across a pixel. At this angle the projected disk
        # is a small-angle approximation to the exact cone.
        expected = []
        for column in range(width):
            fractions = []
            for subpixel in range(8):
                x = 2.2 * (2 * (column + (subpixel + .5) / 8) / width - 1)
                x = max(-1., min(1., x))
                fractions.append(.5 + (math.asin(x) + x * math.sqrt(1 - x * x)) / math.pi)
            expected.append(sum(fractions) / len(fractions))
        rmse = math.sqrt(sum((a / lit - b) ** 2 for a, b in zip(profile, expected)) / width)
        self.assertLess(rmse, .02, f"Relative penumbra profile RMSE: {rmse:.4f}")
