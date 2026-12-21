# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location("interfaces", Path(__file__).resolve().parents[1] /
                                             "compare_shader_interfaces.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

ASM = """
OpEntryPoint GLCompute %21 "main"
OpDecorate %4 ArrayStride 16
OpMemberDecorate %5 0 Offset 0
OpMemberDecorate %7 0 Offset 8
%1 = OpTypeInt 32 0
%2 = OpConstant %1 4096
%3 = OpTypeVector %1 4
%4 = OpTypeArray %3 %2
%5 = OpTypeStruct %4
%6 = OpTypePointer PhysicalStorageBuffer %5
%7 = OpTypeStruct %6
%8 = OpTypePointer PushConstant %7
%9 = OpVariable %8 PushConstant
"""


class InterfaceTests(unittest.TestCase):
    def test_renumbering_and_names(self):
        changed = 'OpName %11 "anything"\n' + ASM.replace("%1", "%11")
        self.assertEqual(tool.interface(ASM), tool.interface(changed))

    def test_equivalent_type_aliases_and_samplers(self):
        same = ASM.replace("Struct %6", "Struct %6 %6")
        split = same.replace("%6 %6", "%6 %11") + "%11 = OpTypePointer PhysicalStorageBuffer %5\n"
        self.assertEqual(tool.interface(same), tool.interface(split))
        tool.interface(ASM.replace("OpTypeStruct %4", "OpTypeSampler"))

    def test_nested_changes(self):
        for old, new in (("Stride 16", "Stride 32"), ("Offset 8", "Offset 0"),
                         ("4096", "4097"), ("32 0", "32 1"), ("GLCompute", "Vertex")):
            with self.subTest(field=old):
                self.assertNotEqual(tool.interface(ASM), tool.interface(ASM.replace(old, new)))

    def test_recursive_and_missing_types(self):
        tool.interface(ASM.replace("Struct %4", "Struct %6"))
        with self.assertRaises(ValueError):
            tool.interface(ASM.replace("Struct %4", "Struct %77"))

    def test_descriptor_location_and_access(self):
        s = "OpDecorate %9 DescriptorSet 0\nOpDecorate %9 Binding 2\n" + ASM.replace(
            "PushConstant", "StorageBuffer")
        for changed in (s.replace("Binding 2", "Binding 3"), "OpDecorate %9 NonWritable\n" + s):
            self.assertNotEqual(tool.interface(s), tool.interface(changed))
