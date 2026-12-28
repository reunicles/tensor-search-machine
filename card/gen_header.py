#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Writes registers.h from registers.rdl, for the driver, the firmware and the simulated
card. Run it after changing registers.rdl. Needs: pip install systemrdl-compiler"""
import os
from systemrdl import RDLCompiler, RDLWalker, RDLListener

here = os.path.dirname(os.path.abspath(__file__))
rdl = RDLCompiler()
rdl.compile_file(os.path.join(here, "registers.rdl"))
top = rdl.elaborate().top
out = ["// SPDX-License-Identifier: BSD-2-Clause",
       "// Made by gen_header.py from registers.rdl. Do not edit.",
       "#ifndef TS_REGISTERS_H", "#define TS_REGISTERS_H", ""]
enums = {}

class Lines(RDLListener):
    def enter_Reg(self, node):
        name = "TS_REG_" + node.inst_name.upper()
        out.append(f"#define {name:44} 0x{node.address_offset:02x}")
        for f in node.fields():
            if f.low == 0 and f.high == 63: continue
            field = f"TS_{node.inst_name.upper()}_{f.inst_name.upper()}"
            out.append(f"#define {field + '_SHIFT':44} {f.low}")
            out.append(f"#define {field + '_MASK':44} 0x{((1 << f.width) - 1) << f.low:x}ull")
            if f.get_property("sw").name == "r" and f.get_property("hw").name == "na" and f.get_property("reset") is not None:
                out.append(f"#define {field + '_VALUE':44} 0x{f.get_property('reset'):x}")
            if (e := f.get_property("encode")): enums[e.type_name] = e

RDLWalker().walk(top, Lines())
for name, e in enums.items():
    out.append("")
    prefix = "TS_" + name.removesuffix("_e").upper() + "_"
    out += [f"#define {prefix + m.name.upper():44} {m.value}" for m in e]
out += ["", "#endif", ""]
open(os.path.join(here, "registers.h"), "w").write("\n".join(out))
