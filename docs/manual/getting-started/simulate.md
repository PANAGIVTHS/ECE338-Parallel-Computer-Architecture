# Simulate the GPU

This stage needs only the open-source tools of
[Install the tools](install.md#for-the-simulation), and no board.

## Run the test suites

```bash
./gpgpu rtl all
```

This compiles the test programs, works out the result each one must give, then
simulates the GPU in Verilator on all of them, in three suites:

| Suite | What it tests |
| --- | --- |
| `smx` | The GPU core alone, with direct access to its memories |
| `e2e` | The whole GPU, driven like the host drives it: AXI4-Lite and the interrupt |
| `ddr` | Kernels that write to the framebuffers in DDR memory |

It takes about two minutes on a 12-core PC; most of it is compiling the
simulations. Verilator prints some warnings while it compiles: they are
expected.

**Check:** the command ends without an error, and every test of every suite
prints a `[SUCCESS]` line, such as:

```text
[SUCCESS] Test 46 passed in 392 cycles.
```

A failed test stops the command with an error, and its output names the test. [Testing the RTL](../guides/rtl-tests.md) explains the suites, their
logs and how to see their waveforms.

## Build a kernel

```bash
./gpgpu software programs:ripple:all
```

This builds `software/programs/ripple/ripple.c` twice: for RISC-V, as the GPU
runs it, and for your PC, to compare against. **Check:** it lists the RISC-V
instructions the kernel uses, and writes the instruction memory image to
`build/software/programs/ripple/ripple_instructions.mem`.

The other kernels are the folders of `software/programs/`.
`./gpgpu software --help` lists what you can do with each.

Next: [Build the hardware and the host](build.md).
