/*
 * Copyright 2011 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include "include/core/SkData.h"
#include "include/core/SkRefCnt.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/private/base/SkAssert.h"
#include "include/private/gpu/ganesh/GrTypesPriv.h"
#include "src/core/SkLRUCache.h"
#include "src/core/SkTHash.h"
#include "src/gpu/ganesh/GrCaps.h"
#include "src/gpu/ganesh/GrDirectContextPriv.h"
#include "src/gpu/ganesh/GrProgramDesc.h"
#include "src/gpu/ganesh/gl/GrGLGpu.h"
#include "src/gpu/ganesh/gl/GrGLProgram.h"
#include "src/gpu/ganesh/gl/builders/GrGLProgramBuilder.h"

#include <memory>
#include <utility>

class GrProgramInfo;

struct GrGLGpu::ProgramCache::Entry {
    Entry(sk_sp<GrGLProgram> program)
        : fProgram(std::move(program)) {}

    Entry(const GrGLPrecompiledProgram& precompiledProgram)
        : fPrecompiledProgram(precompiledProgram) {}

    // Takes ownership of a program still compiling, whose result has not been read.
    Entry(const GrGLPrecompiledProgram& started, const GrGLInterface* gl)
        : fPrecompiledProgram(started), fStartedOn(gl) {}

    ~Entry() {
        if (fStartedOn) {
            GR_GL_CALL(fStartedOn, DeleteProgram(fPrecompiledProgram.fProgramID));
        }
    }

    sk_sp<GrGLProgram> fProgram;
    GrGLPrecompiledProgram fPrecompiledProgram;
    // Set while the entry owns a program that was started and not used yet, which may turn out to
    // have failed to link.
    const GrGLInterface* fStartedOn = nullptr;
};

GrGLGpu::ProgramCache::ProgramCache(int runtimeProgramCacheSize)
    : fCapacity(runtimeProgramCacheSize)
    , fMap(runtimeProgramCacheSize) {
}

GrGLGpu::ProgramCache::~ProgramCache() {}

void GrGLGpu::ProgramCache::abandon() {
    fMap.foreach([](const GrProgramDesc*, std::unique_ptr<Entry>* e) {
        if ((*e)->fProgram) {
            (*e)->fProgram->abandon();
        }
        (*e)->fStartedOn = nullptr;
    });

    this->reset();
}

void GrGLGpu::ProgramCache::reset() {
    fMap.reset();
}

sk_sp<GrGLProgram> GrGLGpu::ProgramCache::findOrCreateProgram(GrDirectContext* dContext,
                                                              const GrProgramInfo& programInfo) {
    const GrCaps* caps = dContext->priv().caps();

    GrProgramDesc desc = caps->makeDesc(/*renderTarget*/nullptr, programInfo);
    if (!desc.isValid()) {
        GrCapsDebugf(caps, "Failed to gl program descriptor!\n");
        return nullptr;
    }

    Stats::ProgramCacheResult stat;
    sk_sp<GrGLProgram> tmp = this->findOrCreateProgramImpl(dContext, desc, programInfo, &stat);
    if (!tmp) {
        fStats.incNumInlineCompilationFailures();
    } else {
        fStats.incNumInlineProgramCacheResult(stat);
    }

    return tmp;
}

sk_sp<GrGLProgram> GrGLGpu::ProgramCache::findOrCreateProgram(GrDirectContext* dContext,
                                                              const GrProgramDesc& desc,
                                                              const GrProgramInfo& programInfo,
                                                              Stats::ProgramCacheResult* stat) {
    sk_sp<GrGLProgram> tmp = this->findOrCreateProgramImpl(dContext, desc, programInfo, stat);
    if (!tmp) {
        fStats.incNumPreCompilationFailures();
    } else {
        fStats.incNumPreProgramCacheResult(*stat);
    }

    return tmp;
}

sk_sp<GrGLProgram> GrGLGpu::ProgramCache::findOrCreateProgramImpl(GrDirectContext* dContext,
                                                                  const GrProgramDesc& desc,
                                                                  const GrProgramInfo& programInfo,
                                                                  Stats::ProgramCacheResult* stat) {
    *stat = Stats::ProgramCacheResult::kHit;
    std::unique_ptr<Entry>* entry = fMap.find(desc);
    if (entry && !(*entry)->fProgram && (*entry)->fStartedOn) {
        GrGLGpu* gpu = static_cast<GrGLGpu*>(dContext->priv().getGpu());
        GrGLuint programID = (*entry)->fPrecompiledProgram.fProgramID;
        GrGLint linked = GR_GL_INIT_ZERO;
        GR_GL_CALL(gpu->glInterface(), GetProgramiv(programID, GR_GL_LINK_STATUS, &linked));
        (*entry)->fStartedOn = nullptr;
        if (!linked) {
            // Compile it again in the ordinary way, which reports what is wrong with it.
            GR_GL_CALL(gpu->glInterface(), DeleteProgram(programID));
            sk_sp<GrGLProgram> program =
                    GrGLProgramBuilder::CreateProgram(dContext, desc, programInfo);
            if (!program) {
                fMap.remove(desc);
                fStats.incNumCompilationFailures();
                return nullptr;
            }
            (*entry)->fProgram = std::move(program);
            return (*entry)->fProgram;
        }
    }
    if (entry && !(*entry)->fProgram) {
        // We've pre-compiled the GL program, but don't have the GrGLProgram scaffolding
        const GrGLPrecompiledProgram* precompiledProgram = &((*entry)->fPrecompiledProgram);
        SkASSERT(precompiledProgram->fProgramID != 0);
        (*entry)->fProgram = GrGLProgramBuilder::CreateProgram(dContext, desc, programInfo,
                                                               precompiledProgram);
        if (!(*entry)->fProgram) {
            // Should we purge the program ID from the cache at this point?
            SkDEBUGFAIL("Couldn't create program from precompiled program");
            fStats.incNumCompilationFailures();
            return nullptr;
        }
        fStats.incNumPartialCompilationSuccesses();
        *stat = Stats::ProgramCacheResult::kPartial;
    } else if (!entry) {
        // We have a cache miss
        sk_sp<GrGLProgram> program = GrGLProgramBuilder::CreateProgram(dContext, desc, programInfo);
        if (!program) {
            fStats.incNumCompilationFailures();
            return nullptr;
        }
        fStats.incNumCompilationSuccesses();
        entry = fMap.insert(desc, std::make_unique<Entry>(std::move(program)));
        *stat = Stats::ProgramCacheResult::kMiss;
    }

    return (*entry)->fProgram;
}

void GrGLGpu::ProgramCache::startPrograms(GrDirectContext* dContext,
                                          SkSpan<const GrProgramInfo* const> programInfos,
                                          skia_private::TArray<GrProgramDesc>* compiling) {
    skia_private::THashMap<GrProgramDesc, const GrProgramInfo*, DescHash> needed;
    for (const GrProgramInfo* programInfo : programInfos) {
        GrProgramDesc desc =
                dContext->priv().caps()->makeDesc(/*renderTarget*/nullptr, *programInfo);
        if (desc.isValid()) {
            needed.set(desc, programInfo);
        }
    }
    // Starting a program must not evict another this flush needs, which would compile it twice.
    // Half of the cache is left for the programs not listed here, such as those of text.
    if (needed.count() > fCapacity / 2) {
        return;
    }
    // Looking every program up first makes the ones already cached the last to be evicted.
    skia_private::TArray<std::pair<const GrProgramDesc*, const GrProgramInfo*>> missing;
    needed.foreach([&](const GrProgramDesc& desc, const GrProgramInfo** programInfo) {
        if (!fMap.find(desc)) {
            missing.push_back({&desc, *programInfo});
        }
    });
    for (auto [desc, programInfo] : missing) {
        GrGLPrecompiledProgram started;
        if (GrGLProgramBuilder::StartProgram(dContext, *desc, *programInfo, &started)) {
            const GrGLInterface* gl =
                    static_cast<GrGLGpu*>(dContext->priv().getGpu())->glInterface();
            fMap.insert(*desc, std::make_unique<Entry>(started, gl));
        }
    }
    if (compiling) {
        needed.foreach([&](const GrProgramDesc& desc, const GrProgramInfo**) {
            if (this->isCompiling(desc)) {
                compiling->push_back(desc);
            }
        });
    }
}

bool GrGLGpu::ProgramCache::isCompiling(const GrProgramDesc& desc) {
    std::unique_ptr<Entry>* entry = fMap.find(desc);
    if (!entry || !(*entry)->fStartedOn) {
        return false;
    }
    // COMPLETION_STATUS_KHR, which unlike the link status does not wait for the program.
    static constexpr GrGLenum kCompletionStatus = 0x91B1;
    GrGLint complete = 1;
    GR_GL_CALL((*entry)->fStartedOn,
               GetProgramiv((*entry)->fPrecompiledProgram.fProgramID, kCompletionStatus, &complete));
    return !complete;
}

bool GrGLGpu::ProgramCache::precompileShader(GrDirectContext* dContext,
                                             const SkData& key,
                                             const SkData& data) {
    GrProgramDesc desc;
    if (!GrProgramDesc::BuildFromData(&desc, key.data(), key.size())) {
        return false;
    }

    std::unique_ptr<Entry>* entry = fMap.find(desc);
    if (entry) {
        // We've already seen/compiled this shader
        return true;
    }

    GrGLPrecompiledProgram precompiledProgram;
    if (!GrGLProgramBuilder::PrecompileProgram(dContext, &precompiledProgram, data)) {
        return false;
    }

    fMap.insert(desc, std::make_unique<Entry>(precompiledProgram));
    return true;
}
