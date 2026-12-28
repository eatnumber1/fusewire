# libfuse: what the benchmarks compare with

`//bench` measures fusewire's example against `passthrough_hp`, the example that
[libfuse](https://github.com/libfuse/libfuse) calls its high-performance one.
Both serve an existing directory. Nothing else uses libfuse, and a project that
depends on fusewire does not get it.

`MODULE.bazel` pins a release by its hash (`@libfuse`), and `libfuse.BUILD`
builds the library and the example from it, with the compiler and the
optimization that fusewire's own code gets.

## Licence

The library is LGPL-2.1, the example GPL-2.0. The example is a program of its
own that a benchmark starts. No code of fusewire links either.
