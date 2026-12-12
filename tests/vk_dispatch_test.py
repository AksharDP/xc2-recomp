"""Compile the Vulkan command resolver against a fake driver, without a GPU or game data."""
from pathlib import Path
import os
import platform
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DispatchTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def missing(message):
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError(message)
            raise unittest.SkipTest(message)

        # The recorder includes x86 intrinsics. Only the resolver executable runs;
        # the recorder object is inspected without executing AVX instructions.
        if platform.machine().lower() not in ('amd64', 'x86_64'):
            missing('x86-64 host required to compile the command recorder')
        default = 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'
        cls.cc = shutil.which(os.environ.get('CC', default))
        if not cls.cc:
            missing('Clang required')
        cls.nm = shutil.which(str(Path(cls.cc).with_name('nm.exe' if os.name == 'nt' else 'nm')))
        if not cls.nm:
            cls.nm = shutil.which('nm')
        if not cls.nm:
            missing('nm required')
        include = Path(cls.cc).parent.parent / 'include'
        vma_env = os.environ.get('VMA_INCLUDE_DIR')
        vma = next((p for p in ([Path(vma_env)] if vma_env else []) +
                    [include / 'vma', include, Path('/usr/include')]
                    if (p / 'vk_mem_alloc.h').is_file()), None)
        vk_env = os.environ.get('VULKAN_INCLUDE_DIR')
        vulkan = next((p for p in ([Path(vk_env)] if vk_env else []) +
                       [include, Path('/usr/include')]
                       if (p / 'vulkan/vulkan.h').is_file()), None)
        if vma is None:
            missing('Vulkan Memory Allocator headers required')
        if vulkan is None:
            missing('Vulkan headers required')
        cls.includes = ['-I', str(ROOT / 'runtime'), '-I', str(vma), '-I', str(vulkan)]

    def test_device_eligibility_before_ranking(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('eligibility.exe' if os.name == 'nt' else 'eligibility')
            subprocess.run([self.cc, '-std=c17', '-Wall', '-Wextra', '-Werror', *self.includes,
                            str(ROOT / 'tests/vk_dispatch_require_fixture.c'), '-o', str(exe)],
                           check=True, timeout=60)
            subprocess.run([str(exe)], check=True, timeout=10)

    def test_recorder_uses_dispatch_in_direct_and_replay_calls(self):
        # Compile the actual recorder, including its token-pasted direct and
        # replay calls. No core 1.3 command import may bypass the dispatch table.
        commands = ('BeginRendering', 'EndRendering', 'PipelineBarrier2', 'WriteTimestamp2',
                    'BindVertexBuffers2', 'SetCullMode', 'SetFrontFace', 'SetPrimitiveTopology',
                    'SetViewportWithCount', 'SetScissorWithCount', 'SetDepthTestEnable',
                    'SetDepthWriteEnable', 'SetDepthCompareOp', 'SetStencilTestEnable', 'SetStencilOp',
                    'SetDepthBiasEnable', 'SetRasterizerDiscardEnable', 'SetPrimitiveRestartEnable')
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / 'recorder.o'
            compiled = subprocess.run([self.cc, '-c', '-O0', '-march=x86-64-v3', *self.includes,
                                       str(ROOT / 'runtime/vk_rec.c'), '-o', str(obj)],
                                      capture_output=True, text=True, timeout=60)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            symbols = subprocess.run([self.nm, '-u', str(obj)], capture_output=True, text=True, check=True, timeout=30)
            imports = {line.split()[-1] for line in symbols.stdout.splitlines() if line.strip()}
            self.assertIn('vk_api', imports)
            for command in commands:
                self.assertNotIn('vkCmd' + command, imports)

    def test_core_aliases_and_missing_entrypoints(self):
        source = r'''
#include <assert.h>
#include <stdint.h>
#include "vk_dispatch.h"
static int use_ext, missing, call_index;
static const char *core[] = {"vkCmdBeginRendering", "vkCmdEndRendering", "vkCmdPipelineBarrier2",
    "vkCmdWriteTimestamp2", "vkCmdBindVertexBuffers2", "vkQueueSubmit2",
    "vkCmdSetCullMode",
    "vkCmdSetFrontFace",
    "vkCmdSetPrimitiveTopology",
    "vkCmdSetViewportWithCount",
    "vkCmdSetScissorWithCount",
    "vkCmdSetDepthTestEnable",
    "vkCmdSetDepthWriteEnable",
    "vkCmdSetDepthCompareOp",
    "vkCmdSetStencilTestEnable",
    "vkCmdSetStencilOp",
    "vkCmdSetDepthBiasEnable",
    "vkCmdSetRasterizerDiscardEnable",
    "vkCmdSetPrimitiveRestartEnable"};
static const char *ext[] = {"vkCmdBeginRenderingKHR", "vkCmdEndRenderingKHR", "vkCmdPipelineBarrier2KHR",
    "vkCmdWriteTimestamp2KHR", "vkCmdBindVertexBuffers2EXT", "vkQueueSubmit2KHR",
    "vkCmdSetCullModeEXT",
    "vkCmdSetFrontFaceEXT",
    "vkCmdSetPrimitiveTopologyEXT",
    "vkCmdSetViewportWithCountEXT",
    "vkCmdSetScissorWithCountEXT",
    "vkCmdSetDepthTestEnableEXT",
    "vkCmdSetDepthWriteEnableEXT",
    "vkCmdSetDepthCompareOpEXT",
    "vkCmdSetStencilTestEnableEXT",
    "vkCmdSetStencilOpEXT",
    "vkCmdSetDepthBiasEnableEXT",
    "vkCmdSetRasterizerDiscardEnableEXT",
    "vkCmdSetPrimitiveRestartEnableEXT"};
static VKAPI_ATTR void VKAPI_CALL stub(void) {}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get(VkDevice d, const char *name) {
    assert(d == (VkDevice)(uintptr_t)42);
    int i = call_index++;
    assert(i < 19 && !strcmp(name, (use_ext ? ext : core)[i]));
    return i == missing ? NULL : stub;
}
int main(void) {
    VkApiDispatch table, zero = {0};
    for (use_ext = 0; use_ext < 2; use_ext++) {
        for (missing = -1; missing < 19; missing++) {
            memset(&table, 0x7f, sizeof table);
            call_index = 0;
            int ok = vk_api_load(&table, (VkDevice)(uintptr_t)42, get, use_ext);
            assert(call_index == 19);
            assert(ok == (missing == -1));
            if (!ok) assert(!memcmp(&table, &zero, sizeof table));
            else {
                assert(table.QueueSubmit2 && table.BeginRendering && table.EndRendering);
                assert(table.PipelineBarrier2 && table.WriteTimestamp2 && table.BindVertexBuffers2);
                assert(table.SetCullMode);
                assert(table.SetFrontFace);
                assert(table.SetPrimitiveTopology);
                assert(table.SetViewportWithCount);
                assert(table.SetScissorWithCount);
                assert(table.SetDepthTestEnable);
                assert(table.SetDepthWriteEnable);
                assert(table.SetDepthCompareOp);
                assert(table.SetStencilTestEnable);
                assert(table.SetStencilOp);
                assert(table.SetDepthBiasEnable);
                assert(table.SetRasterizerDiscardEnable);
                assert(table.SetPrimitiveRestartEnable);
            }
        }
    }
    assert(!vk_api_load(&table, VK_NULL_HANDLE, NULL, 0));
    assert(!memcmp(&table, &zero, sizeof table));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'resolver.c'
            exe = Path(tmp) / ('resolver.exe' if os.name == 'nt' else 'resolver')
            src.write_text(source, encoding='utf-8')
            compiled = subprocess.run([self.cc, '-O2', *self.includes, str(src), '-o', str(exe)],
                                      capture_output=True, text=True, timeout=60)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            self.assertEqual(subprocess.run([str(exe)], timeout=10).returncode, 0)


if __name__ == '__main__':
    unittest.main()
