# RISC-V GPGPU

A small general-purpose GPU for FPGAs, written in SystemVerilog. You write a
kernel in C, the RISC-V compiler builds it, and every lane of the GPU runs it at
the same time on its own data.

<img src="images/cube.gif" alt="A flat-shaded cube spinning in perspective over a dark gradient" width="100%">

*The `cube` kernel, 32 lanes, 1280×720, one frame per run of the kernel.*

The project started in the course ECE338 Parallel Computer Architecture.
To build it yourself, from the simulation to a picture on HDMI, follow
[Getting started](getting-started/index.md).

> **Note:** This manual is being written. It has the build and test guides for
> now; the other chapters follow.

## The system

The GPU is one streaming multiprocessor. It fetches one instruction at a time,
and all its lanes, the streaming processors, execute it in lockstep. The number
of lanes is a configuration option.

```mermaid
flowchart LR
    host["Host"] -- AXI4-Lite --> gpu["GPGPU"]
    gpu -- IRQ --> host
    gpu -- AXI4 --> ddr["DDR"]
    ddr --> scan["Scanout"]
```

- A **program** has kernels, which the GPU runs, and a host program in C, which
  runs on the ARM processor of the Zynq. The host program launches the kernels,
  moves their data and prints over a serial port. The same program also runs
  on a PC, with a simulator in place of the GPU.
- A **kernel** works on DDR memory: global memory and two framebuffers. Inside
  the GPU, block RAM holds the shared memory and the stack of every lane.
- The **display scanout** shows a framebuffer on HDMI, without the help of the
  GPU or the host.

## Where things are

| Folder | What is in it |
| --- | --- |
| `hardware/rtl/gpgpu/` | The GPU, in SystemVerilog |
| `hardware/bd/` | The Vivado block design around it |
| `software/programs/` | Programs: kernels and their host programs |
| `software/runtime/` | The runtime that programs use, and the simulator of the GPU |
| `software/host/` | The board's monitor, which loads programs, and the GPU driver |
| `tests/hardware/rtl/` | The RTL test benches and test cases |
| `tools/gpgpu/` | The `./gpgpu` command, which builds, tests and runs all of it |
| `config/` | The configuration of the command and of the hardware |
