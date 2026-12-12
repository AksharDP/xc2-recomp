"""Compile synthetic shader pairs, run the actual C pass, and validate its SPIR-V.

Needs a C compiler, glslangValidator, spirv-as and spirv-val. No game files. CC may name an already-built test driver
through --driver instead (useful with MSVC). Outputs stay in ignored build/varying-test/.
"""
import argparse
import os
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "varying-test"


def run(*args):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f"{args}: exit {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result


def words(path):
    data = path.read_bytes()
    return list(struct.unpack(f"<{len(data) // 4}I", data))


def without_math_import(path, target):
    """Ryujinx omits GLSL.std.450 when the original shader needs no extended math instructions."""
    w = words(path)
    assert not any(op == 12 for op, _ in instructions(w)), "fixture unexpectedly uses extended instructions"
    out = w[:5]
    for op, operands in instructions(w):
        if op != 11:  # OpExtInstImport; leave the now-unused id as a harmless gap
            out += [((len(operands) + 1) << 16) | op, *operands]
    target.write_bytes(struct.pack(f"<{len(out)}I", *out))


def instructions(w):
    at = 5
    while at < len(w):
        n, op = w[at] >> 16, w[at] & 65535
        assert n and at + n <= len(w)
        yield op, w[at + 1:at + n]
        at += n


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def geometry_locations(path):
    """The generated geometry stage's routing: each output location to the input location whose value it stores."""
    ops = list(instructions(words(path)))
    location = {a[0]: a[2] for op, a in ops if op == 71 and a[1] == 30}
    loaded = {a[1]: a[2] for op, a in ops if op == 61}
    extracted = {a[1]: a[2] for op, a in ops if op == 81}
    routes = {}
    for op, a in ops:
        if op == 62 and a[0] in location:
            source = loaded.get(extracted.get(a[1], a[1]))
            if source in location:
                routes[location[a[0]]] = location[source]
    return routes


def evaluate(path, viewport, positions, attributes, routes=None):
    """Execute the generated SPIR-V arithmetic, not a reimplementation of the repair formula. routes: geometry mode,
    the fragment stage's flat array locations to the vertex stage's locations (geometry_locations)."""
    ops = list(instructions(words(path)))
    decorations = {}
    for op, a in ops:
        if op == 71:
            decorations.setdefault(a[0], {})[a[1]] = a[2:]
    arrays = {a[0] for op, a in ops if op == 28}
    pointee = {a[0]: a[2] for op, a in ops if op == 32}
    memory, value, types, private = {}, {}, {}, set()
    for op, a in ops:
        if op in (21, 22):
            types[a[0]] = op
        elif op == 43:
            value[a[1]] = struct.unpack("<f", struct.pack("<I", a[2]))[0] if types.get(a[0]) == 22 else a[2]
        elif op == 59 and a[2] != 7:
            var, storage = a[1:3]
            d = decorations.get(var, {})
            per_vertex = 5285 in d or (routes is not None and 14 in d and pointee.get(a[0]) in arrays)
            if storage == 6:
                private.add(var)
            elif storage == 2 and d.get(33) == [0]:
                memory[var] = [viewport]
            elif storage == 1 and d.get(11) == [15]:
                memory[var] = [viewport[0] + viewport[2] * .6, viewport[1] + viewport[3] * .4, .5, 1.]
            elif storage == 1 and per_vertex:
                location = d[30][0]
                if routes is not None:
                    location = routes[location]
                memory[var] = attributes.get(location, positions)
            value[var] = (var, ())
    generated_stores = 0
    for op, a in ops:
        if op in (65, 66):
            base, indexes = value[a[2]]
            value[a[1]] = base, indexes + tuple(int(value[i]) for i in a[3:])
        elif op == 61:
            var, indexes = value[a[2]]
            if var not in memory:
                continue
            x = memory[var]
            for i in indexes:
                x = x[i]
            value[a[1]] = x
        elif op == 81:
            if a[2] in value:
                x = value[a[2]]
                for i in a[3:]:
                    x = x[i]
                value[a[1]] = x
        elif op in (129, 131, 133, 136):
            x, y = value[a[2]], value[a[3]]
            value[a[1]] = f32({129: lambda: x + y, 131: lambda: x - y, 133: lambda: x * y, 136: lambda: x / y}[op]())
        elif op == 12 and a[3] == 50:
            x, y, z = (value[i] for i in a[4:7])
            value[a[1]] = f32(x * y + z)
        elif op == 12 and a[3] == 4:  # FAbs
            value[a[1]] = abs(value[a[4]])
        elif op == 12 and a[3] == 40:  # FMax
            value[a[1]] = max(value[a[4]], value[a[5]])
        elif op == 180:  # OpFOrdEqual
            value[a[1]] = value[a[2]] == value[a[3]]
        elif op == 167:  # OpLogicalAnd
            value[a[1]] = value[a[2]] and value[a[3]]
        elif op == 169:  # OpSelect
            value[a[1]] = value[a[3]] if value[a[2]] else value[a[4]]
        elif op == 80:
            if all(i in value for i in a[2:]):
                value[a[1]] = [value[i] for i in a[2:]]
        elif op == 62 and a[0] in private:
            memory[a[0]] = value[a[1]]
            generated_stores += 1
            if generated_stores == len(private):
                return list(memory[i] for i in sorted(private))
    raise AssertionError("generated interpolation did not initialize its Private inputs")


def oracle(positions, q, attribute):
    # Solve homogeneous barycentric equations with Gaussian elimination, independently of the emitted cross products.
    matrix = [[p[0] - q[0] * p[3] for p in positions] + [0.],
              [p[1] - q[1] * p[3] for p in positions] + [0.], [1., 1., 1., 1.]]
    for col in range(3):
        pivot = max(range(col, 3), key=lambda r: abs(matrix[r][col]))
        matrix[col], matrix[pivot] = matrix[pivot], matrix[col]
        scale = matrix[col][col]
        matrix[col] = [x / scale for x in matrix[col]]
        for row in range(3):
            if row != col:
                scale = matrix[row][col]
                matrix[row] = [x - scale * y for x, y in zip(matrix[row], matrix[col])]
    weights = [row[3] for row in matrix]
    return [sum(weights[i] * attribute[i][c] for i in range(3)) for c in range(4)]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", type=Path)
    parser.add_argument("--glslang", default="glslangValidator")
    parser.add_argument("--validator", default="spirv-val")
    parser.add_argument("--assembler", default="spirv-as")
    a = parser.parse_args()
    BUILD.mkdir(parents=True, exist_ok=True)
    driver = a.driver.resolve() if a.driver else BUILD / ("varying_repair.exe" if os.name == "nt" else "varying_repair")
    if not a.driver:
        run(os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-g",
            ROOT / "tests/varying_repair.c", ROOT / "runtime/vk_varying.c", "-o", driver)
        allocation_driver = BUILD / ("varying_allocation.exe" if os.name == "nt" else "varying_allocation")
        run(os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-g",
            ROOT / "tests/varying_allocation.c", "-o", allocation_driver)
        print(run(allocation_driver).stdout.strip())
    vertex = """#version 450
layout(location=0) in vec4 position;
layout(location=0) out vec4 colour;
layout(location=1) flat out int material;
void main() { gl_Position = position; colour = position * 0.25; material = gl_VertexIndex; }
"""
    fragment = """#version 450
layout(location=0) in vec4 colour;
layout(location=1) flat in int material;
layout(location=0) out vec4 target;
void main() { target = colour + vec4(float(material) * 0.0); }
"""
    for env in ("vulkan1.1", "vulkan1.3"):
        for stage, source in (("vert", vertex), ("frag", fragment)):
            src = BUILD / f"test.{stage}"
            src.write_text(source)
            run(a.glslang, "-V", "--target-env", env, src, "-o", BUILD / f"{stage}.spv")
        vo, fo = BUILD / "out.vert.spv", BUILD / "out.frag.spv"
        print(run(driver, BUILD / "vert.spv", BUILD / "frag.spv", vo, fo).stdout.strip())
        for out in (vo, fo):
            run(a.validator, "--target-env", env, out)
        f = words(fo)
        assert sum(op == 71 and x[1] == 5285 for op, x in instructions(f)) == 2
        # Offset and negative viewport height, all-positive W, a vertex behind the camera, and a vertex at W=0.
        for viewport in ([0., 720., 1280., -720.], [17., 971., 1920., -1080.], [0., 0., 640., 360.]):
            for positions in ([[-2., -2., 0., 1.], [2., -2., 0., 1.], [0., 2., 0., 2.]],
                              [[-10000., -10000., 0., 1.], [10000., -10000., 0., 1.], [0., 10000., 0., -.5]],
                              [[-2., -2., 0., 1.], [2., -2., 0., 1.], [0., 2., 0., 0.]]):
                values = [[.25, .5, .75, 1.], [.5, 1., 1.5, 2.], [1., 2., 3., 4.]]
                actual = evaluate(fo, viewport, positions, {0: values})[0]
                expected = oracle(positions, [.2, -.2], values)
                assert max(abs(x - y) for x, y in zip(actual, expected)) < 2e-5, (actual, expected)
                constant = [[.375, .375, .375, .375]] * 3
                assert evaluate(fo, viewport, positions, {0: constant})[0] == constant[0]
        # No spare interface slot (two locations, 8 components): the pass must decline without returning partial modules.
        skipped = subprocess.run([str(driver), str(BUILD / "vert.spv"), str(BUILD / "frag.spv"), str(vo), str(fo), "8"], capture_output=True)
        assert skipped.returncode == 3
        # Built-ins count against the limits too. With 16 components a free location exists (locations 0 and 1 are
        # used, 4 are available), but locations 0-2 and the vertex stage's gl_PerVertex block need more than 16.
        crowded = subprocess.run([str(driver), str(BUILD / "vert.spv"), str(BUILD / "frag.spv"), str(vo), str(fo), "16"], capture_output=True)
        assert crowded.returncode == 3, crowded.stdout
        roomy = subprocess.run([str(driver), str(BUILD / "vert.spv"), str(BUILD / "frag.spv"), str(vo), str(fo), "32"], capture_output=True)
        assert roomy.returncode == 0, roomy.stdout
        print(env, "SPIR-V validation, numerical interpolation and constant preservation passed")
        # Small/thin primitives near a camera close-up: expanding a homogeneous determinant about the origin loses
        # most of its significant bits. Compare emitted arithmetic with the independent solver at the same FP32 q.
        viewport = [0., 800., 1280., -800.]
        q = [f32(f32(.6) * 2 - 1), f32(f32(.4) * 2 - 1)]
        values = [[0.] * 4, [1.] * 4, [0.] * 4]
        for scale in (.001, .0001, .00001):
            positions = [[f32((.2 + dx) * w), f32((-.2 + dy) * w), 0., w]
                         for dx, dy, w in ((-scale, -scale, 2.), (scale, -scale, 3.), (0., scale, 4.))]
            actual = evaluate(fo, viewport, positions, {0: values})[0]
            expected = oracle(positions, q, values)
            assert max(abs(x - y) for x, y in zip(actual, expected)) < 2e-6, (scale, actual, expected)
        print(env, "thin-triangle interpolation regression passed")
        # The real translator already has a support UBO at binding zero. Reuse its struct and append the viewport
        # member; declaring a differently typed second UBO at the same binding is not a portable shader interface.
        support = BUILD / "support.frag"
        support.write_text(fragment.replace("void main()", "layout(set=0,binding=0) uniform Support { vec4 original; };\nvoid main()")
                           .replace("target = colour", "target = original + colour"))
        run(a.glslang, "-V", "--target-env", env, support, "-o", BUILD / "support.frag.spv")
        sv, sf = BUILD / "support-out.vert.spv", BUILD / "support-out.frag.spv"
        run(driver, BUILD / "vert.spv", BUILD / "support.frag.spv", sv, sf)
        for out in (sv, sf):
            run(a.validator, "--target-env", env, out)
        bindings = [x[0] for op, x in instructions(words(sf)) if op == 71 and x[1:] == [33, 0]]
        assert len(bindings) == 1, bindings
        assert any(op == 72 and x[1:] == [1, 35, 1408] for op, x in instructions(words(sf)))
        print(env, "existing support-buffer regression passed")
        # Glslang always declares GLSL.std.450. Exercise the path used by Ryujinx shaders without one:
        # the repair introduces Fma and must generate a complete, NUL-terminated OpExtInstImport.
        no_import = BUILD / "no-import.frag.spv"
        without_math_import(BUILD / "frag.spv", no_import)
        run(a.validator, "--target-env", env, no_import)
        print(run(driver, BUILD / "vert.spv", no_import, vo, fo).stdout.strip())
        for out in (vo, fo):
            run(a.validator, "--target-env", env, out)
        imports = [bytes(struct.pack(f"<{len(x) - 1}I", *x[1:])) for op, x in instructions(words(fo)) if op == 11]
        assert imports == [b"GLSL.std.450\0\0\0\0"]
        assert evaluate(fo, [0., 720., 1280., -720.], positions, {0: constant})[0] == constant[0]
        print(env, "missing-math-import regression passed")
        viewport = [0., 720., 1280., -720.]
        q = [f32(f32(.6) * 2 - 1), f32(f32(.4) * 2 - 1)]
        # A fragment on the edge between vertices 1 and 2 takes their value, however large vertex 0's is: a
        # difference form taken about vertex 0 would lose the edge's value to rounding.
        positions = [[.2, 1., 0., 1.], [-.8, q[1], 0., 1.], [1.2, q[1], 0., 1.]]
        actual = evaluate(fo, viewport, positions, {0: [[2. ** 25] * 4, [1.] * 4, [1.] * 4]})[0]
        assert max(abs(x - 1.) for x in actual) < 1e-6, actual
        # A common scale of the clip coordinates draws the same triangle; the weights must not overflow or underflow.
        positions = [[-2., -2., 0., 1.], [2., -2., 0., 1.], [0., 2., 0., 2.]]
        values = [[.25, .5, .75, 1.], [.5, 1., 1.5, 2.], [1., 2., 3., 4.]]
        expected = oracle(positions, q, values)
        for scale in (2. ** -80, 2. ** 70):
            scaled = [[f32(c * scale) for c in vertex] for vertex in positions]
            actual = evaluate(fo, viewport, scaled, {0: values})[0]
            assert max(abs(x - y) for x, y in zip(actual, expected)) < 2e-5, (scale, actual, expected)
        print(env, "edge value and clip-scale regressions passed")
        # An input read through InterpolateAtCentroid needs an Input pointer: it keeps its own path while the other
        # smooth input is repaired.
        centroid = BUILD / "centroid.frag"
        centroid.write_text(fragment.replace("layout(location=1) flat in int material;",
                                             "layout(location=1) flat in int material;\nlayout(location=2) in vec4 shade;")
                            .replace("target = colour", "target = interpolateAtCentroid(shade) + colour"))
        centroid_vertex = BUILD / "centroid.vert"
        centroid_vertex.write_text(vertex.replace("layout(location=1) flat out int material;",
                                                  "layout(location=1) flat out int material;\nlayout(location=2) out vec4 shade;")
                                   .replace("colour = position * 0.25;", "colour = position * 0.25; shade = position;"))
        run(a.glslang, "-V", "--target-env", env, centroid, "-o", BUILD / "centroid.frag.spv")
        run(a.glslang, "-V", "--target-env", env, centroid_vertex, "-o", BUILD / "centroid.vert.spv")
        assert run(driver, BUILD / "centroid.vert.spv", BUILD / "centroid.frag.spv", vo, fo).stdout.strip() == "repaired inputs: 1"
        for out in (vo, fo):
            run(a.validator, "--target-env", env, out)
        print(env, "explicit interpolation regression passed")
        # A Location on a block member is outside the pass's location mask: it declines rather than risk an overlap.
        block_vertex, block_fragment = BUILD / "block.vert", BUILD / "block.frag"
        block_vertex.write_text(vertex.replace("void main() {", "out Extra { layout(location=2) vec4 extra; } blk;\nvoid main() { blk.extra = position;"))
        block_fragment.write_text(fragment.replace("void main()", "in Extra { layout(location=2) vec4 extra; } blk;\nvoid main()")
                                  .replace("target = colour", "target = blk.extra + colour"))
        run(a.glslang, "-V", "--target-env", env, block_vertex, "-o", BUILD / "block.vert.spv")
        run(a.glslang, "-V", "--target-env", env, block_fragment, "-o", BUILD / "block.frag.spv")
        declined = subprocess.run([str(driver), str(BUILD / "block.vert.spv"), str(BUILD / "block.frag.spv"), str(vo), str(fo)],
                                  capture_output=True)
        assert declined.returncode == 3, declined.stdout
        print(env, "block member location regression passed")
        # A support UBO the shader declares but never reads: the repair reads it, so from SPIR-V 1.4 it must be in
        # the entry point's interface.
        unused = BUILD / "unused-support.frag"
        unused.write_text(fragment.replace("void main()", "layout(set=0,binding=0) uniform Support { vec4 original; };\nvoid main()"))
        run(a.glslang, "-V", "--target-env", env, unused, "-o", BUILD / "unused-support.frag.spv")
        run(driver, BUILD / "vert.spv", BUILD / "unused-support.frag.spv", vo, fo)
        for out in (vo, fo):
            run(a.validator, "--target-env", env, out)
        print(env, "unused support-buffer regression passed")
        # An input read through a copy of its pointer (OpCopyObject): the rewrite retypes only access chains, so that
        # input keeps its own path while the input read directly is repaired. Glslang never copies a pointer, so the
        # pair is assembled.
        copy_vertex, copy_fragment = BUILD / "copy.vert.spvasm", BUILD / "copy.frag.spvasm"
        copy_vertex.write_text(POINTER_COPY_VERTEX)
        copy_fragment.write_text(POINTER_COPY_FRAGMENT)
        for src in (copy_vertex, copy_fragment):
            run(a.assembler, "--target-env", env, src, "-o", src.with_suffix(".spv"))
            run(a.validator, "--target-env", env, src.with_suffix(".spv"))
        out = run(driver, copy_vertex.with_suffix(".spv"), copy_fragment.with_suffix(".spv"), vo, fo).stdout.strip()
        assert out == "repaired inputs: 1", out
        for out in (vo, fo):
            run(a.validator, "--target-env", env, out)
        print(env, "copied input pointer regression passed")
        check_geometry(a, env, driver, vertex, fragment)


def compile_pair(a, env, name, vertex, fragment):
    """Compiles a vertex and fragment source to BUILD/<name>.vert.spv and BUILD/<name>.frag.spv."""
    for stage, source in (("vert", vertex), ("frag", fragment)):
        src = BUILD / f"{name}.{stage}"
        src.write_text(source)
        run(a.glslang, "-V", "--target-env", env, src, "-o", BUILD / f"{name}.{stage}.spv")
    return BUILD / f"{name}.vert.spv", BUILD / f"{name}.frag.spv"


def geometry_status(driver, go, vs, fs, vo, fo, *limits):
    return subprocess.run([str(driver), "--geometry", str(go), str(vs), str(fs), str(vo), str(fo), *map(str, limits)],
                          capture_output=True).returncode


def check_geometry(a, env, driver, vertex, fragment):
    """Geometry mode, for GPUs without fragment shader barycentrics: a generated geometry stage hands the fragment
    stage the three vertices' values as flat arrays. The same interpolation checks run on its fragment stage."""
    vo, go, fo = BUILD / "geom-out.vert.spv", BUILD / "geom-out.geom.spv", BUILD / "geom-out.frag.spv"
    # A flat input the repair leaves alone takes the provoking vertex's value, which a pass-through geometry stage
    # cannot identify (Vulkan may hand it the triangle's vertices rotated): geometry mode declines such a pair.
    assert geometry_status(driver, go, BUILD / "vert.spv", BUILD / "frag.spv", vo, fo) == 3
    # The geometry pair passes a noperspective input through at location 1 instead of the flat int.
    flat_in = "layout(location=1) flat in int material;"
    tint_vertex = vertex.replace("layout(location=1) flat out int material;", "layout(location=1) noperspective out vec4 tint;") \
                        .replace("material = gl_VertexIndex;", "tint = position;")
    tint_fragment = fragment.replace(flat_in, "layout(location=1) noperspective in vec4 tint;") \
                            .replace("float(material) * 0.0", "tint.x * 0.0")
    gv, gf = compile_pair(a, env, "geom", tint_vertex, tint_fragment)
    out = run(driver, "--geometry", go, gv, gf, vo, fo).stdout.strip()
    assert out == "repaired inputs: 1", out
    for module in (vo, go, fo):
        run(a.validator, "--target-env", env, module)
    f = list(instructions(words(fo)))
    assert not any(op == 71 and x[1] == 5285 for op, x in f), "geometry mode must not use PerVertexKHR"
    assert not any(op == 17 and x[0] == 5284 for op, x in f), "geometry mode must not need fragment barycentrics"
    routes = geometry_locations(go)
    # The input at location 1 is passed through where it was; the colour and the clip positions move to arrays.
    assert routes.get(1) == 1, routes
    g = list(instructions(words(go)))
    tint_out = [x[0] for op, x in g if op == 71 and x[1:] == [30, 1] and
                any(op2 == 59 and y[1] == x[0] and y[2] == 3 for op2, y in g)]
    assert tint_out and any(op == 71 and x[0] == tint_out[0] and x[1] == 13 for op, x in g), \
        "the passed input keeps NoPerspective on the geometry stage's output"
    values = [[.25, .5, .75, 1.], [.5, 1., 1.5, 2.], [1., 2., 3., 4.]]
    for viewport in ([0., 720., 1280., -720.], [17., 971., 1920., -1080.], [0., 0., 640., 360.]):
        for positions in ([[-2., -2., 0., 1.], [2., -2., 0., 1.], [0., 2., 0., 2.]],
                          [[-10000., -10000., 0., 1.], [10000., -10000., 0., 1.], [0., 10000., 0., -.5]]):
            actual = evaluate(fo, viewport, positions, {0: values}, routes)[0]
            expected = oracle(positions, [.2, -.2], values)
            assert max(abs(x - y) for x, y in zip(actual, expected)) < 2e-5, (actual, expected)
    print(env, "geometry mode: SPIR-V validation, routing and numerical interpolation passed")
    # A clip distance the vertex stage writes would be dropped by the geometry stage: geometry mode declines the pair,
    # the barycentric mode still repairs it.
    clip = BUILD / "clip.vert"
    clip.write_text(tint_vertex.replace("tint = position;", "tint = position; gl_ClipDistance[0] = position.x;")
                    .replace("void main()", "out float gl_ClipDistance[1];\nvoid main()"))
    run(a.glslang, "-V", "--target-env", env, clip, "-o", BUILD / "clip.vert.spv")
    assert geometry_status(driver, go, BUILD / "clip.vert.spv", gf, vo, fo) == 3
    assert run(driver, BUILD / "clip.vert.spv", gf, vo, fo).stdout.strip() == "repaired inputs: 1"
    # The same through a copy of the clip distance's pointer, which no access chain roots at the output variable.
    # Glslang never copies a pointer, so the vertex stage is assembled.
    copy_clip = BUILD / "copy-clip.vert.spvasm"
    copy_clip.write_text(CLIP_POINTER_COPY_VERTEX)
    run(a.assembler, "--target-env", env, copy_clip, "-o", copy_clip.with_suffix(".spv"))
    run(a.validator, "--target-env", env, copy_clip.with_suffix(".spv"))
    _, plain = compile_pair(a, env, "plain", vertex, fragment.replace(flat_in + "\n", "")
                            .replace(" + vec4(float(material) * 0.0)", ""))
    assert geometry_status(driver, go, copy_clip.with_suffix(".spv"), plain, vo, fo) == 3
    # A fragment stage reading the primitive id needs the geometry stage to write it: geometry mode declines.
    primitive = BUILD / "primitive.frag"
    primitive.write_text(tint_fragment.replace("tint.x * 0.0", "tint.x * 0.0 + float(gl_PrimitiveID)"))
    run(a.glslang, "-V", "--target-env", env, primitive, "-o", BUILD / "primitive.frag.spv")
    assert geometry_status(driver, go, gv, BUILD / "primitive.frag.spv", vo, fo) == 3
    # Three locations per array: with 32 components (8 locations) the passed input keeps 1, the colour takes 2-4 and
    # the clip positions 5-7; with 28 there is no room left and the pass declines.
    assert geometry_status(driver, go, gv, gf, vo, fo, 32) == 0
    assert geometry_status(driver, go, gv, gf, vo, fo, 28) == 3
    # Location indices have their own limit: a passed input at location 20 fits 128 components everywhere, but a
    # geometry stage with 64 input components has locations 0-15 only.
    high_vertex = tint_vertex.replace("location=1) noperspective", "location=20) noperspective")
    high_fragment = tint_fragment.replace("location=1) noperspective", "location=20) noperspective")
    hv, hf = compile_pair(a, env, "high", high_vertex, high_fragment)
    assert geometry_status(driver, go, hv, hf, vo, fo, 128, 128) == 0
    assert geometry_status(driver, go, hv, hf, vo, fo, 128, 64) == 3
    # A passed input decorated Sample keeps the decoration, which needs the SampleRateShading capability.
    sv, sf = compile_pair(a, env, "sample", tint_vertex.replace("noperspective out", "sample out"),
                          tint_fragment.replace("noperspective in", "sample in"))
    assert geometry_status(driver, go, sv, sf, vo, fo) == 0
    run(a.validator, "--target-env", env, go)
    print(env, "geometry mode: flat input, clip distance (direct and copied pointer), primitive id, location budget, "
          "location index and sample regressions passed")


POINTER_COPY_VERTEX = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos %a %b
OpDecorate %pos BuiltIn Position
OpDecorate %a Location 0
OpDecorate %b Location 1
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%v4 = OpTypeVector %float 4
%pout = OpTypePointer Output %v4
%one = OpConstant %float 1
%c1 = OpConstantComposite %v4 %one %one %one %one
%pos = OpVariable %pout Output
%a = OpVariable %pout Output
%b = OpVariable %pout Output
%main = OpFunction %void None %fn
%l = OpLabel
OpStore %pos %c1
OpStore %a %c1
OpStore %b %c1
OpReturn
OpFunctionEnd
"""

POINTER_COPY_FRAGMENT = """OpCapability Shader
%glsl = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %a %b %o
OpExecutionMode %main OriginUpperLeft
OpDecorate %a Location 0
OpDecorate %b Location 1
OpDecorate %o Location 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%v4 = OpTypeVector %float 4
%pin = OpTypePointer Input %v4
%pout = OpTypePointer Output %v4
%a = OpVariable %pin Input
%b = OpVariable %pin Input
%o = OpVariable %pout Output
%main = OpFunction %void None %fn
%l = OpLabel
%copy = OpCopyObject %pin %a
%x = OpLoad %v4 %copy
%y = OpLoad %v4 %b
%sum = OpFAdd %v4 %x %y
OpStore %o %sum
OpReturn
OpFunctionEnd
"""

# A vertex stage that writes a clip distance only through a copy of the clip distance array's pointer.
CLIP_POINTER_COPY_VERTEX = """OpCapability Shader
OpCapability ClipDistance
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %position %pos %clip %colour
OpDecorate %position Location 0
OpDecorate %pos BuiltIn Position
OpDecorate %clip BuiltIn ClipDistance
OpDecorate %colour Location 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%v4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u1 = OpConstant %uint 1
%i0 = OpConstant %int 0
%clip_t = OpTypeArray %float %u1
%pin = OpTypePointer Input %v4
%pout = OpTypePointer Output %v4
%pclip = OpTypePointer Output %clip_t
%pfloat = OpTypePointer Output %float
%position = OpVariable %pin Input
%pos = OpVariable %pout Output
%clip = OpVariable %pclip Output
%colour = OpVariable %pout Output
%main = OpFunction %void None %fn
%l = OpLabel
%p = OpLoad %v4 %position
OpStore %pos %p
OpStore %colour %p
%x = OpCompositeExtract %float %p 0
%copy = OpCopyObject %pclip %clip
%c0 = OpAccessChain %pfloat %copy %i0
OpStore %c0 %x
OpReturn
OpFunctionEnd
"""


if __name__ == "__main__":
    main()
