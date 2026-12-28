# Clang's libraries

`//third_party/clang:analysis` and `:tooling` are names for the libraries of
Clang that dircachefs builds from LLVM's source. `//kernel` reads the kernel's
code with them. Only fusewire's own build has them: the dependency is a
`dev_dependency` of `MODULE.bazel`, so a project that uses fusewire gets none.

## Pin

Nothing is pinned here. dircachefs pins LLVM's version, address and checksum
(`third_party/llvm` there), and `MODULE.bazel` pins dircachefs's commit.

## Updating the pin

1. Set the new commit of dircachefs in `MODULE.bazel`.
2. `bazel mod deps --lockfile_mode=update`.
3. `bazel test //kernel/...`: a new Clang may have kinds of nodes that
   `kernel/extract/kinds.cc` does not list, and its test names them.
