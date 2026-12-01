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

**Check:** the command ends without an error, and every test of every suite
prints a `[SUCCESS]` line, such as:

```text
[SUCCESS] Test 46 passed in 392 cycles.
```

A failed test stops the command with an error, and its output names the test. [Testing the RTL](../guides/rtl-tests.md) explains the suites, their
logs and how to see their waveforms.

## Run a program

```bash
./gpgpu software programs:ripple:sim
```

A program is a folder of `software/programs/`: its kernel, which the GPU runs,
and its host program, which launches the kernel. This command builds the kernel
for RISC-V and the host program for your PC, where a simulator of the GPU takes
the place of the hardware, then runs it. `ripple` draws 120 frames and compares
one of them with the same picture computed on the PC. **Check:** it ends with:

```text
ripple: 120 frames in 15049 ms, 7.97 frames/s
PASS
GPGPU_EXIT 0
```

The frame rate depends on your PC. To see the frames, give a directory, and
every frame is written there as a PPM image:

```bash
GPGPU_SIM_FRAMES=/tmp/frames ./gpgpu software programs:ripple:sim
```

The other programs are the other folders of `software/programs/`.
`./gpgpu software --help` lists what you can do with each.

Next: [Build the hardware and the host](build.md).
