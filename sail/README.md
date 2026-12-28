# Machine-readable spec

| File | Contents |
|---|---|
| `Xtsearch/xtsearch_insts.sail` | The four instructions: encoding, reserved cases, results, assembly syntax |
| `Xtsearch/xtsearch_types.sail` | The element formats of the dot products (FP16 only for now) |
| `integration.patch` | Registers the extension with the official RISC-V model |

The spec is written in [Sail](https://github.com/rems-project/sail). It passes the Sail
0.20.3 type checker as part of the
[official RISC-V model](https://github.com/riscv/sail-riscv) at commit `63268e3`.
