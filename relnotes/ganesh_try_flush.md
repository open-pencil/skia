* `GrDirectContext::tryFlushAndSubmit(SkSurface*)` has been added. Where the GL driver supports
  `KHR_parallel_shader_compile` and `GrContextOptions::fStartProgramsBeforeFlush` is set, it returns
  false rather than wait for programs to compile. The work stays with the context, and a later call
  flushes it once the programs are ready.
