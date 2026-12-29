#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Write docs/chip-spec.pdf, the spec as a document for people.

Usage: python3 card/spec/document.py [--check] [--html FILE]
Needs: pip install systemrdl-compiler markdown pypdf, and node with Playwright's Chromium

docs/spec/spec.md is the text. A line that starts with ::: asks for something made from the
machine-readable files: a register drawing, a table of sizes, a state diagram. Functions below
named do_... answer them. --check builds no PDF. It fails if the sources have changed since the
PDF was made, or if the text names something that no longer exists.
"""
import hashlib
import html
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import tomllib

import markdown
from systemrdl.node import RegNode

import blocks as inner
import drawings
from generate import CARD, load, registers

ROOT = CARD.parent
TEXT = ROOT / "docs" / "spec" / "spec.md"
PDF = ROOT / "docs" / "chip-spec.pdf"
BUILT = ROOT / "docs" / "spec" / "built-from.txt"
WEB = "https://github.com/reunicles/tensor-search-machine/blob/main/"
RULE_FILES = {"D": "properties.sail", "C": "chip_properties.sail"}
INSTRUCTIONS = "sail/Xtsearch/xtsearch_insts.sail"


class Problem(Exception):
    pass


def esc(text):
    return html.escape(text or "", quote=False)


def tidy(text):
    return re.sub(r"\s+", " ", text or "").strip()


def words(name):
    """nothing_starts_before_ready -> Nothing starts before ready"""
    text = name.replace("_", " ").replace("the drivers spec", "the driver's spec").replace(" pcie ", " PCIe ")
    return text[0].upper() + text[1:]


def size_text(n):
    for shift, unit in ((30, "GB"), (20, "MB"), (10, "KB")):
        if n >= 1 << shift and n % (1 << shift) == 0:
            return f"{n >> shift} {unit}"
    return f"{n:,} bytes"


def html_table(head, rows, css="", caption=None):
    out = [f'<table class="{css}">'] + ([caption] if caption else [])
    out.append("<thead><tr>" + "".join(f"<th>{h}</th>" for h in head) + "</tr></thead><tbody>")
    for row in rows:
        attributes = ""
        if isinstance(row, tuple):
            attributes, row = row
        out.append(f"<tr{attributes}>" + "".join(f"<td>{c}</td>" for c in row) + "</tr>")
    return "\n".join(out) + "</tbody></table>"


class Document:
    def __init__(self):
        self.chip = tomllib.loads((CARD / "chip.toml").read_text())
        self.blocks = inner.load_blocks(CARD, self.chip)
        self.maps = {"ts_card": load("registers.rdl", "ts_card"),
                     "ts_command": load("commands.rdl", "ts_command"),
                     "ts_segment": load("commands.rdl", "ts_segment"),
                     "ts_trace_entry": load("chip.rdl", "ts_trace_entry")}
        for name, _, node in self.blocks:
            if node is not None:
                self.maps.setdefault(node.inst_name if name in ("dma", "streamer") else name, node)
        self.figures, self.tables = [], []
        self.rules = {}
        for letter, file in RULE_FILES.items():
            source = (CARD / "spec" / file).read_text()
            found = re.findall(r"((?://[^\n]*\n)*)\$property\nfunction (\w+)", source)
            for i, (comment, name) in enumerate(found, 1):
                about = tidy(" ".join(line.lstrip("/ ") for line in comment.splitlines()))
                self.rules[name] = {"id": f"{letter}{i}", "about": about, "file": file, "cited": []}
        self.cited_errors = set()

    # ---- pieces ----

    def source_note(self, *files):
        links = ", ".join(f'<a href="{WEB}{f}">{f}</a>' for f in files)
        return f'<div class="from">Generated from {links or "the files themselves"}</div>'

    def generated(self, body, *files):
        return f'<div class="gen">\n{self.source_note(*files)}\n{body}\n</div>'

    def caption(self, kind, text):
        entries = self.figures if kind == "Figure" else self.tables
        number = len(entries) + 1
        anchor = f"{kind.lower()}-{number}"
        entries.append((anchor, number, text))
        tag = "caption" if kind == "Table" else "div"
        return f'<{tag} class="cap" id="{anchor}"><b>{kind} {number}:</b> {esc(text)}</{tag}>'

    def figure(self, svg, title):
        return f'<div class="fig">{svg}{self.caption("Figure", title)}</div>'

    def source_of(self, top):
        if top in ("ts_command", "ts_segment"):
            return "card/commands.rdl"
        return "card/registers.rdl" if top == "ts_card" else "card/chip.rdl"

    def node(self, top):
        if top not in self.maps:
            raise Problem(f"no registers called {top}")
        return self.maps[top]

    def register(self, top, name):
        for path, r in inner.registers(self.node(top)):
            if isinstance(r, RegNode) and ".".join(n.inst_name for n in path) == name:
                return r
        raise Problem(f"{top} has no register {name}")

    # ---- what the text can ask for ----

    def do_registers(self, top):
        """Every register of one block: a table, and a drawing where there are several fields."""
        node = self.node(top)
        out = [f"<p>{esc(tidy(p))}</p>" for p in re.split(r"\n\s*\n", node.get_property("desc") or "") if p.strip()]
        for path, r in inner.registers(node):
            offset, arrays = inner.place(path)
            name = ".".join(n.inst_name for n in path)
            title = tidy(r.get_property("name", default=None))
            title = "" if title == r.inst_name else title.rstrip(".")
            where = f"0x{offset:02x}" + "".join(f" + 0x{stride:x} × i, i = 0 to {count - 1}" for count, stride in arrays)
            head = (f'<div class="reg" id="reg-{top}-{name}"><div class="regname"><span class="off">{where}</span>'
                    f'<code>{name}</code><span class="title">{esc(title)}</span></div>')
            about = tidy(r.get_property("desc"))
            fields = r.fields()
            plain = len(fields) == 1 and not (fields[0].get_property("desc") or fields[0].get_property("encode"))
            if plain:
                f = fields[0]
                reset = f.get_property("reset")
                facts = [f"{f.width} bits" if f.width > 1 else "1 bit", inner.access(f)]
                if reset is not None:
                    facts.append(f"0x{reset:x} after a reset")
                body = f'<p class="one">{", ".join(facts)}.</p>'
            else:
                body = drawings.bits([(f.inst_name, f.high, f.low) for f in fields], r.size * 8) if len(fields) > 1 else ""
                rows = []
                for f in sorted(fields, key=lambda f: -f.high):
                    reset, meaning = f.get_property("reset"), esc(tidy(f.get_property("desc")))
                    if f.get_property("encode"):
                        meaning += "<br>" * bool(meaning) + "<br>".join(
                            f"{m.value} <code>{m.name}</code> {esc(tidy(m.rdl_desc))}" for m in f.get_property("encode"))
                    rows.append([f"{f.high}:{f.low}" if f.width > 1 else str(f.low), f"<code>{f.inst_name}</code>",
                                 inner.access(f), "" if reset is None else f"0x{reset:x}", meaning])
                body += html_table(["Bits", "Field", "Access", "After reset", "Meaning"], rows, "fields")
            out.append(head + (f"<p>{esc(about)}</p>" if about else "") + body + "</div>")
        return self.generated("\n".join(out), self.source_of(top))

    def do_layout(self, top, title):
        """A command or list entry in memory, eight bytes to a line."""
        node = self.node(top)
        members = [(r.inst_name, r.address_offset, r.size) for r in registers(node)]
        rows = []
        for r in registers(node):
            text = tidy(r.get_property("name"))
            about = " ".join(t for t in (text.rstrip(".") + "." if text else "", tidy(r.get_property("desc"))) if t)
            about = esc(about)
            for f in r.fields():
                if f.get_property("encode"):
                    about += "<br>" + "<br>".join(f"{m.value} <code>{m.name}</code> {esc(tidy(m.rdl_desc))}"
                                                 for m in f.get_property("encode"))
                elif f.inst_name.isupper():
                    about += f"<br>Bit {f.low} <code>{f.inst_name}</code>"
            rows.append([f"0x{r.address_offset:02x}", str(r.size), f"<code>{r.inst_name}</code>", about])
        table = html_table(["Offset", "Bytes", "Field", "Meaning"], rows, "layout", self.caption("Table", f"Fields: {title}"))
        return self.generated(self.figure(drawings.memory(members), title) + table, self.source_of(top))

    def do_bytes(self, top, title, *settings):
        """A worked example: field values in, the bytes in memory out."""
        node, members = self.node(top), {r.inst_name: r for r in registers(self.node(top))}
        raw, rows = bytearray(sum(r.size for r in members.values())), []
        for setting in settings:
            name, _, value = setting.partition("=")
            if name not in members:
                raise Problem(f"{top} has no field {name}")
            r, number = members[name], None
            for f in r.fields():
                for m in f.get_property("encode") or ():
                    if m.name == value:
                        number = m.value
                if f.inst_name == value:
                    number = 1 << f.low
            shown = value
            if number is None:
                number = int(value, 0)
            else:
                shown = f"{value} = {number}"
            raw[r.address_offset:r.address_offset + r.size] = number.to_bytes(r.size, "little")
            rows.append([f"0x{r.address_offset:02x}", f"<code>{name}</code>", esc(shown)])
        lines = "\n".join(f"{at:02x}: {raw[at:at + 16].hex(' ')}" for at in range(0, len(raw), 16))
        return self.generated(
            html_table(["Offset", "Field", "Value"], rows, "small", self.caption("Table", title)) +
            f'<p class="one">The same as bytes in memory, lowest address first. Fields not listed are 0.</p><pre>{lines}</pre>',
            self.source_of(top))

    def do_data(self, title, address, *items):
        """Numbers in memory: "u32 6 | what it is". Types are u32, u64, i64 and f32."""
        raw, rows, start = bytearray(), [], int(address, 0)
        for item in items:
            number, what = (p.strip() for p in item.split("|", 1))
            kind, value = number.split()
            form = {"u32": "<I", "u64": "<Q", "i64": "<q", "f32": "<f"}[kind]
            rows.append([f"<code>0x{start + len(raw):x}</code>", kind, esc(value), self.inline(what)])
            raw += struct.pack(form, float(value) if kind == "f32" else int(value, 0))
        lines = "\n".join(f"{start + at:x}: {raw[at:at + 16].hex(' ')}" for at in range(0, len(raw), 16))
        return html_table(["Address", "Type", "Value", "Meaning"], rows, "small", self.caption("Table", title)) + f"<pre>{lines}</pre>"

    def do_decode(self, top, name, value):
        """A worked example: what one value of a register says."""
        r, number, rows = self.register(top, name), int(value, 0), []
        for f in sorted(r.fields(), key=lambda f: -f.high):
            part = number >> f.low & (1 << f.width) - 1
            meaning = tidy(f.get_property("desc")).rstrip(".")
            if f.width == 1:
                meaning = ("Yes: " if part else "No: ") + meaning
            for m in f.get_property("encode") or ():
                if m.value == part:
                    meaning = f"{m.name}: {tidy(m.rdl_desc)}"
            rows.append([f"{f.high}:{f.low}" if f.width > 1 else str(f.low), f"<code>{f.inst_name}</code>", hex(part), esc(meaning)])
        return self.generated(html_table(["Bits", "Field", "Value", "Meaning"], rows, "small",
                                         self.caption("Table", f"Reading {name} = {value}")), self.source_of(top))

    def do_instruction(self, name, example="", *settings):
        """The bits of one instruction, from its encdec line, and one example word."""
        source = (ROOT / INSTRUCTIONS).read_text()
        found = re.search(rf"mapping clause encdec = {name}\((.*?)\)\s*<->(.*?)\n\s*when", source, re.S)
        if not found:
            raise Problem(f"no instruction {name}")
        widths = {"encdec_ts_format": 3, "encdec_ts_load_format": 2, "vs2_field": 5}
        fields, high = [], 31
        for part in found.group(2).split("@"):
            part = part.strip()
            constant = re.fullmatch(r"0b([01]+)", part)
            typed = re.fullmatch(r"(\w+) : bits\((\d+)\)", part)
            call = re.fullmatch(r"(\w+)\((\w+)\)", part)
            if constant:
                width, label, value = len(constant[1]), constant[1], int(constant[1], 2)
            elif typed:
                width, label, value = int(typed[2]), typed[1], None
            elif call:
                width, label, value = widths.get(call[1], 5), call[2], None
            elif part in widths:
                width, label, value = widths[part], "vs2", None
            else:
                raise Problem(f"{name}: cannot read {part}")
            fields.append((label, high, high - width + 1, value))
            high -= width
        if high != -1:
            raise Problem(f"{name} is not 32 bits long")
        values = {k: int(v, 0) for k, v in (s.split("=") for s in settings)}
        word = 0
        for label, _, low, value in fields:
            word |= (values.pop(label, 0) if value is None else value) << low
        if values:
            raise Problem(f"{name} has no field {', '.join(values)}")
        body = self.figure(drawings.bits([f[:3] for f in fields], 32, constants=True), f"Encoding of {self.mnemonic(name)}")
        if example:
            body += f'<p class="one">Example: <code>{esc(example)}</code> is the word <code>0x{word:08x}</code>.</p>'
        return self.generated(body, INSTRUCTIONS)

    def mnemonic(self, name):
        return {"TS_VFWBDOT": "ts.vfwbdot.vv", "TS_VLFWBDOT": "ts.vlfwbdot", "TS_VTOPK": "ts.vtopk.vfx",
                "TS_LDSHAPE": "ts.ldshape"}[name]

    def do_sizes(self, title, *lines):
        """key | what it is. The value comes from chip.toml."""
        rows = []
        for line in lines:
            key, what = (p.strip() for p in line.split("|", 1))
            note = " (assumed)" if re.search(rf"^{key.split('.')[-1]}\s*=[^#\n]*#\s*assumed", (CARD / "chip.toml").read_text(), re.M) else ""
            rows.append([esc(what), self.value(key) + note, f"<code>{key}</code>"])
        return self.generated(html_table(["Size", "Value", "Name in chip.toml"], rows, "", self.caption("Table", title)), "card/chip.toml")

    def value(self, key):
        at = self.chip
        for part in re.findall(r'"[^"]+"|[^.]+', key):
            try:
                at = at[part.strip('"')]
            except (KeyError, TypeError):
                raise Problem(f"chip.toml has no {key}") from None
        if key.endswith("bytes"):
            return size_text(at)
        return f"{at:,}" if isinstance(at, int) and at < 1 << 20 else hex(at) if isinstance(at, int) else str(at)

    def do_map(self, title):
        what = {"debug": "Debug module", "boot_rom": "Boot ROM", "sram": "SRAM of the search units", "dram": "Card memory",
                "clock_setup": "Supplier's clock registers", "pcie_setup": "Supplier's PCIe registers",
                "dram_setup": "Supplier's DDR5 registers", "uart": "UART", "gpio": "Pins", "i3c": "I2C and I3C",
                "spi_flash": "SPI flash", "card_registers": "Registers the driver sees", "dma": "DMA engine",
                "streamer": "Streamer",
                "trace_buffer": "The recorder's entries"}
        rows = []
        for name, block, node in self.blocks:
            copies = f", one for each of {block['count']} units" if "count" in block else ""
            source = block.get("registers", "")
            owner = {"": "", "supplier": "Differs from card to card"}.get(
                source, "Open source block" if source.startswith("blocks/") else "Ours")
            end = block["base"] + block["bytes"] * block.get("count", 1) - 1
            rows.append([f"<code>0x{block['base']:010x}</code>", f"<code>0x{end:010x}</code>", f"<code>{name}</code>",
                         what.get(name) or esc(node.get_property("name")), size_text(block["bytes"]) + copies, owner])
        return self.generated(html_table(["From", "To", "Name", "What it is", "Size", "Registers"], rows, "",
                                         self.caption("Table", title)), "card/chip.toml")

    def do_reach(self, title):
        """Who may reach which block, worked out from may_reach in chip.sail."""
        source = (CARD / "spec" / "chip.sail").read_text()
        masters = re.search(r"enum master = \{(.*?)\}", source, re.S)[1].replace(" ", "").split(",")
        body = re.search(r"function may_reach.*?match who \{(.*?)\n  \}", source, re.S)[1]
        arms = dict(re.findall(r"(\w+) => (.*?),", body))
        shown = {"MAIN_CORE": "Core 0", "UNIT_CORE": "Unit cores", "DEBUGGER": "Debugger", "DMA_ENGINE": "DMA engine",
                 "STREAMER_READS": "Streamer reads", "STREAMER_WRITES": "Streamer writes", "HOST": "Over PCIe"}
        rows = []
        for name, _, _ in self.blocks:
            row = [f"<code>{name}</code>"]
            for master in masters:
                rule = arms.get(master, arms["_"])
                python = re.sub(r"AT_(\w+)|\bNOWHERE\b", lambda m: repr(m[1] or ""), rule).replace("&", " and ").replace("|", " or ")
                row.append("●" if eval(python, {"r": name}) else "")  # our own file, checked by Sail
            rows.append(row)
        return self.generated(html_table(["Block"] + [shown[m] for m in masters], rows, "reach", self.caption("Table", title)),
                              "card/spec/chip.sail")

    def do_stages(self, title):
        source = (CARD / "spec" / "card.sail").read_text()
        body = re.search(r"function next_stage.*?match s \{(.*?)\n  \}", source, re.S)[1]
        steps = re.findall(r"(\w+) => (\w+),", body)
        if not re.search(r"if not_bool\(worked\) then FAILED", source):
            raise Problem("next_stage in card.sail no longer fails the way that the drawing says")
        return self.generated(self.figure(drawings.stages(steps, "FAILED"), title), "card/spec/card.sail")

    def do_errors(self, title, *lines):
        """code | where to look first. Every code of the source needs a line."""
        advice = dict((p.strip() for p in line.split("|", 1)) for line in lines)
        codes = list(self.register("ts_card", "status").get_child_by_name("error_code").get_property("encode"))
        return self.advice_table(title, codes, advice, "card/registers.rdl")

    def do_engine_errors(self, title, *lines):
        advice = dict((p.strip() for p in line.split("|", 1)) for line in lines)
        codes = list(self.register("ts_engine", "status").get_child_by_name("status").get_property("encode"))
        return self.advice_table(title, codes, advice, "card/chip.rdl")

    def advice_table(self, title, codes, advice, source):
        missing = {m.name for m in codes} ^ set(advice)
        if missing:
            raise Problem(f"{title}: no line, or an unknown one, for {', '.join(sorted(missing))}")
        rows = [[str(m.value), f"<code>{m.name}</code>", esc(tidy(m.rdl_desc)), f'<span class="hand">{self.inline(advice[m.name])}</span>']
                for m in codes]
        return self.generated(html_table(["Code", "Name", "Meaning", "Where to look first (written by hand)"], rows, "",
                                         self.caption("Table", title)), source)

    def do_rules(self, letter, title):
        rows = [(f' id="rule-{name}"', [f"<b>{r['id']}</b>", f"<b>{esc(words(name))}.</b> {esc(r['about'])}", f"@@CITED {name}@@"])
                for name, r in self.rules.items() if r["id"].startswith(letter)]
        return self.generated(html_table(["Rule", "What holds", "Used in"], rows, "rules", self.caption("Table", title)),
                              f"card/spec/{RULE_FILES[letter]}")

    def do_index(self, title):
        """Every register address of the chip, to look up a number from a log."""
        out = []
        for name, block, node in self.blocks:
            if node is None:
                continue
            items = []
            for path, r in inner.registers(node):
                offset, arrays = inner.place(path)
                names = [n.inst_name for n in path]
                if len(names) > 1 and names[-1] == names[-2]:
                    names.pop()
                more = "".join(f" +{stride:x}i" for _, stride in arrays)
                items.append(f"<div><code>{block['base'] + offset:x}{more}</code> {'.'.join(names).split('I3C_EC.')[-1]}</div>")
            copies = f", then every 0x{block['bytes']:x}" if "count" in block else ""
            out.append(f'<h4 class="plain">{name}{copies}</h4><div class="index">{"".join(items)}</div>')
        return self.generated("\n".join(out), "card/chip.toml", "card/chip.rdl", "card/registers.rdl", "card/blocks/")

    def do_sources(self, title):
        rows = [[f'<a href="{WEB}{p.relative_to(ROOT)}">{p.relative_to(ROOT)}</a>',
                 f"<code>{hashlib.sha256(p.read_bytes()).hexdigest()[:12]}</code>"] for p in sources() if p.suffix != ".py"]
        return self.generated(html_table(["File", "First 12 digits of its SHA-256"], rows, "small", self.caption("Table", title)))

    # ---- hand-written pieces ----

    def do_svg(self, file, title):
        svg = (TEXT.parent / file).read_text()
        return self.figure(re.sub(r"<\?xml.*?\?>", "", svg), title)

    def do_sequence(self, title, *lines):
        return self.figure(drawings.sequence(lines), title)

    def do_timeline(self, title, *lines):
        return self.figure(drawings.timeline(lines), title)

    def do_states(self, title, *lines):
        return self.figure(drawings.states(lines), title)

    def do_table(self, title):
        return "@@TABLE " + self.caption("Table", title) + "@@"

    def do_include(self, file, heading):
        """One section of another page in docs/, so that nothing is written twice."""
        path = TEXT.parent / file
        page = path.resolve().read_text()
        found = re.search(rf"^(#+) {re.escape(heading)}\n(.*?)(?=^#{1,2} |^\1 |\Z)", page, re.S | re.M)
        if not found:
            raise Problem(f"{file} has no section {heading}")
        def link(m):
            target, _, anchor = m[2].partition("#")
            if re.match(r"\w+:", target):
                return m[0]
            target = path.resolve().parent.joinpath(target or path.name).resolve().relative_to(ROOT)
            if str(target) == "docs/registers.md":
                return f"[{m[1]}](#inside)"
            return f"[{m[1]}]({WEB}{target}{'#' + anchor if anchor else ''})"
        body = re.sub(r"(?<!!)\[([^\]]*)\]\(([^)]*)\)", link, found[2])
        body = re.sub(r"^!\[.*\n", "", body, flags=re.M)
        return re.sub(r"^#+ (.*)$", r"**\1**", body, flags=re.M)

    # ---- putting it together ----

    def inline(self, text):
        """For the lines of a request, which Markdown does not see."""
        text = re.sub(r"\[([^\]]+)\]\((#[^)]+)\)", r'<a href="\2">\1</a>', self.expand_values(text))
        return re.sub(r"`([^`]+)`", r"<code>\1</code>", text)

    def expand(self, text):
        held, out, lines, i = [], [], text.split("\n"), 0
        fence = False
        while i < len(lines):
            line = lines[i]
            i += 1
            if line.startswith("```"):
                fence = not fence
            if fence or not line.startswith(":::"):
                out.append(line)
                continue
            parts = [a or b for a, b in re.findall(r'"([^"]*)"|(\S+)', line[3:])]
            while i < len(lines) and lines[i].startswith(": "):
                parts.append(lines[i][2:])
                i += 1
            action = getattr(self, "do_" + parts[0].replace("-", "_"), None)
            if action is None:
                raise Problem(f"unknown request {line}")
            result = action(*parts[1:])
            if parts[0] == "include":
                out += ["", self.expand_values(result), ""]
            elif parts[0] == "table":
                out += ["", result, ""]
            else:
                held.append(result)
                out += ["", f"@@HELD {len(held) - 1}@@", ""]
        return "\n".join(out), held

    def expand_values(self, text):
        return re.sub(r"\{\{([^}]+)\}\}", lambda m: f'<span class="val">{self.value(m[1].strip())}</span>', text)

    def html(self, pages=None):
        text = TEXT.read_text()
        title, front, text = (re.split(r"^%%%.*\n", text, flags=re.M) + ["", ""])[:3]
        text, held = self.expand(self.expand_values(text))
        body = markdown.markdown(text, extensions=["tables", "fenced_code", "attr_list", "sane_lists"])
        body = re.sub(r"<p>@@TABLE (.*?)@@</p>\s*<table>", r"<table>\1", body, flags=re.S)
        if "@@TABLE" in body:
            raise Problem("a table title without a table after it")
        body = re.sub(r"<p>@@HELD (\d+)@@</p>", lambda m: held[int(m[1])], body)

        # Number the headings
        count, contents, sections = [0, 0, 0], [], {}
        appendix = False
        def number(m):
            nonlocal appendix
            level, attributes, name = int(m[1]) - 1, m[2], m[3]
            if "plain" in attributes:
                return m[0]
            if "appendix" in attributes and not appendix:
                appendix, count[0] = True, 0
            count[level - 1] += 1
            count[level:] = [0] * (3 - level)
            first = chr(64 + count[0]) if appendix else str(count[0])
            label = ".".join([first] + [str(c) for c in count[1:level]])
            found = re.search(r'id="([^"]+)"', attributes)
            anchor = found[1] if found else "s-" + label
            if anchor in sections:
                raise Problem(f"two sections are called {anchor}")
            sections[anchor] = label
            contents.append((level, label, name, anchor))
            return f'<h{level + 1} id="{anchor}"><span class="no">{label}</span> {name}</h{level + 1}>'
        body = re.sub(r"<h([2-4])([^>]*)>(.*?)</h\1>", number, body)

        # References
        where = [(m.start(), m[1]) for m in re.finditer(r'<h[2-4] id="([^"]+)"', body)]
        def reference(m):
            kind, name = m[1], m[2]
            here = next((a for at, a in reversed(where) if at < m.start()), None)
            if kind == "rule":
                if name not in self.rules:
                    raise Problem(f"no rule {name}")
                if here and here not in self.rules[name]["cited"]:
                    self.rules[name]["cited"].append(here)
                return f'<a href="#rule-{name}">rule {self.rules[name]["id"]}</a>'
            if name not in sections:
                raise Problem(f"no section {name}")
            return f'<a href="#{name}">{"Appendix" if sections[name][0].isalpha() else "Section"} {sections[name]}</a>'
        body = re.sub(r"\[@(sec|rule):([\w-]+)\]", reference, body)
        front = markdown.markdown(front, extensions=["tables", "attr_list"])
        front = re.sub(r"\[@(sec|rule):([\w-]+)\]", reference, front)
        def cited(m):
            uses = self.rules[m[1]]["cited"]
            if not uses:
                raise Problem(f"the text never mentions the rule {m[1]}")
            return ", ".join(f'<a href="#{a}">{sections[a]}</a>' for a in uses)
        body = re.sub(r"@@CITED (\w+)@@", cited, body)
        for target in re.findall(r'href="#([^"]+)"', body):
            if f'id="{target}"' not in body:
                raise Problem(f"a link to #{target}, which does not exist")
        # A short table stays on one page
        body = re.sub(r'<table(?: class="([^"]*)")?>(.*?)</table>', lambda m: f'<table class="{m[1] or ""}'
                      f'{" keep" if m[2].count("<tr") <= 13 else ""}">{m[2]}</table>', body, flags=re.S)
        body = re.sub(r'href="(\.\./[^"#]*)', lambda m: 'href="' + WEB + str((TEXT.parent / m[1]).resolve().relative_to(ROOT)), body)
        self.sections, self.contents = sections, contents

        page = lambda a: str((pages or {}).get(a, ""))
        toc = "".join(f'<a class="toc l{level}" href="#{a}"><span>{label}</span><span>{name}</span><i></i><b>{page(a)}</b></a>'
                      for level, label, name, a in contents if level < 3)
        lists = "".join(
            f'<h1 class="front">{name}</h1>' + "".join(
                f'<a class="toc l2" href="#{a}"><span>{n}</span><span>{esc(t)}</span><i></i><b>{page(a)}</b></a>' for a, n, t in entries)
            for name, entries in (("Figures", self.figures), ("Tables", self.tables)))
        return f"""<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><title>Tensor search chip</title>
<style>{(TEXT.parent / "spec.css").read_text()}</style></head><body>
<section class="cover">{markdown.markdown(title)}<p class="print">Built from sources {fingerprint()}</p></section>
<section><h1 class="front">Contents</h1>{toc}</section><section>{lists}</section><section>{front}</section>
<main>{body}</main></body></html>"""


def sources():
    """Every file whose change may change the document."""
    spec = CARD / "spec"
    docs = [ROOT / "README.md", ROOT / "docs" / "chip.md", ROOT / "docs" / "card.md"]
    files = [CARD / "chip.toml", *CARD.glob("*.rdl"), *(CARD / "blocks").rglob("*.rdl"), ROOT / INSTRUCTIONS,
             *(spec / f for f in ("card.sail", "chip.sail", *RULE_FILES.values())), *docs,
             *(p for p in TEXT.parent.iterdir() if p != BUILT),
             *(spec / f for f in ("document.py", "drawings.py", "blocks.py", "generate.py"))]
    return sorted(files)


def fingerprint():
    """Of the content, so the same files give the same number on every computer."""
    whole = hashlib.sha256()
    for p in sources():
        whole.update(str(p.relative_to(ROOT)).encode() + b"\0" + p.read_bytes() + b"\0")
    return whole.hexdigest()[:12]


PRINT = r"""
const { chromium } = require('playwright');
(async () => {
  const [from, to] = process.argv.slice(2);
  const browser = await chromium.launch();
  const page = await browser.newPage();
  await page.goto('file://' + from);
  const small = 'font-family:Inter,sans-serif;font-size:7.5px;color:#59636e;width:100%;padding:0 0.85in;display:flex;justify-content:space-between';
  await page.pdf({ path: to, format: 'Letter', printBackground: true, displayHeaderFooter: true, outline: true, tagged: true,
    margin: { top: '0.85in', bottom: '0.7in', left: '0.85in', right: '0.85in' },
    headerTemplate: `<div style="${small}"><span>Tensor search chip, functional spec</span><span>Draft for review</span></div>`,
    footerTemplate: `<div style="${small}"><span>Sources FINGERPRINT</span><span>Page <span class="pageNumber"></span></span></div>` });
  await browser.close();
})();
"""


def print_pdf(text, out):
    with tempfile.TemporaryDirectory() as work:
        work = pathlib.Path(work)
        (work / "spec.html").write_text(text)
        (work / "print.js").write_text(PRINT.replace("FINGERPRINT", fingerprint()))
        subprocess.run(["node", work / "print.js", work / "spec.html", out], check=True)


def page_numbers(pdf):
    from pypdf import PdfReader
    reader = PdfReader(pdf)
    return {name.lstrip("/"): reader.get_destination_page_number(d) + 1 for name, d in reader.named_destinations.items()}


def main():
    try:
        text = Document().html()
        if "--html" in sys.argv:
            pathlib.Path(sys.argv[sys.argv.index("--html") + 1]).write_text(text)
            return 0
        if "--check" in sys.argv:
            if not BUILT.exists() or BUILT.read_text().strip() != fingerprint():
                print("docs/chip-spec.pdf is out of date. Run card/spec/document.py")
                return 1
            return 0
        # Print twice: the page numbers in the contents come from the first time.
        with tempfile.TemporaryDirectory() as work:
            first = pathlib.Path(work) / "first.pdf"
            print_pdf(text, first)
            pages = page_numbers(first)
            print_pdf(Document().html(pages), PDF)
        if page_numbers(PDF) != pages:
            print("the contents moved the pages; run again")
            return 1
        BUILT.write_text(fingerprint() + "\n")
        return 0
    except Problem as problem:
        print(f"docs/spec/spec.md: {problem}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
