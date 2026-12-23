/*
 * Copyright 2026 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/core/SkBitmap.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkBlurTypes.h"
#include "include/core/SkColor.h"
#include "include/core/SkExecutor.h"
#include "include/core/SkImage.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkRect.h"
#include "include/core/SkRefCnt.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkString.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTypes.h"
#include "include/effects/SkRuntimeEffect.h"
#include "include/gpu/GpuTypes.h"
#include "include/gpu/ganesh/GrContextOptions.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/gl/GrGLDirectContext.h"
#include "include/gpu/ganesh/gl/GrGLInterface.h"
#include "include/private/chromium/GrDeferredDisplayList.h"
#include "include/private/chromium/GrDeferredDisplayListRecorder.h"
#include "include/private/chromium/GrSurfaceCharacterization.h"
#include "src/core/SkTHash.h"
#include "tests/CtsEnforcement.h"
#include "tests/Test.h"
#include "tools/ganesh/GrContextFactory.h"
#include "tools/ganesh/gl/GLTestContext.h"

#include <memory>
#include <tuple>

namespace {

constexpr GrGLenum kLinkStatus = 0x8B82;
constexpr GrGLenum kCompletionStatus = 0x91B1;

// A GL context that reports the programs created while 'hold' is in effect as still compiling, and
// counts the calls that would have had to wait for one of them.
class SlowCompiles {
public:
    explicit SlowCompiles(const sk_gpu_test::ContextInfo& ctxInfo, GrContextOptions options = {})
            : fState(std::make_unique<State>()) {
        sk_sp<GrGLInterface> gl(new GrGLInterface(*ctxInfo.glContext()->gl()));
        fState->fCreateProgram = gl->fFunctions.fCreateProgram;
        fState->fGetProgramiv = gl->fFunctions.fGetProgramiv;
        State* state = fState.get();
        gl->fFunctions.fCreateProgram = [state]() -> GrGLuint {
            GrGLuint id = state->fCreateProgram();
            if (state->fHolding) {
                state->fCompiling.add(id);
            }
            return id;
        };
        gl->fFunctions.fGetProgramiv = [state](GrGLuint id, GrGLenum name, GrGLint* value) {
            const bool compiling = state->fCompiling.contains(id);
            if (name == kCompletionStatus) {
                *value = !compiling;
                return;
            }
            if (name == kLinkStatus && compiling) {
                state->fWaits++;
            }
            state->fGetProgramiv(id, name, value);
        };
        gl->fExtensions.add("GL_KHR_parallel_shader_compile");

        options.fStartProgramsBeforeFlush = true;
        fContext = GrDirectContexts::MakeGL(std::move(gl), options);
    }

    GrDirectContext* context() const { return fContext.get(); }

    void hold() { fState->fHolding = true; }
    // Has the programs started so far finish. Those started later are still held.
    void finish() { fState->fCompiling.reset(); }
    void release() {
        fState->fHolding = false;
        this->finish();
    }

    int waits() const { return fState->fWaits; }

    sk_sp<SkSurface> makeSurface(SkColor color = SK_ColorWHITE, int size = kSize) const {
        sk_sp<SkSurface> surface = SkSurfaces::RenderTarget(
                fContext.get(), skgpu::Budgeted::kNo, SkImageInfo::MakeN32Premul(size, size));
        surface->getCanvas()->clear(color);
        fContext->flushAndSubmit(surface.get());
        return surface;
    }

    // Fills with a program that nothing else uses.
    void fillWithNewProgram(SkSurface* surface, SkColor color, const SkRect& rect) {
        const SkColor4f c = SkColor4f::FromColor(color);
        auto [effect, error] = SkRuntimeEffect::MakeForShader(
                SkStringPrintf("half4 main(float2 p) {"
                               "    return half4(%g, %g, %g, 1) + half4(sin(p.x * %d.0) * 0.0);"
                               "}",
                               c.fR, c.fG, c.fB, ++fPrograms));
        SkASSERTF(effect, "%s", error.c_str());
        SkPaint paint;
        paint.setShader(effect->makeShader(/*uniforms=*/nullptr, /*children=*/{}));
        surface->getCanvas()->drawRect(rect, paint);
    }

    static constexpr int kSize = 16;
    static SkRect Left() { return SkRect::MakeWH(kSize / 2, kSize); }
    static SkRect Right() { return SkRect::MakeXYWH(kSize / 2, 0, kSize / 2, kSize); }
    static SkRect All() { return SkRect::MakeWH(kSize, kSize); }

private:
    struct State {
        GrGLFunction<GrGLCreateProgramFn> fCreateProgram;
        GrGLFunction<GrGLGetProgramivFn>  fGetProgramiv;
        skia_private::THashSet<GrGLuint>  fCompiling;
        bool                              fHolding = false;
        int                               fWaits = 0;
    };
    // Outlives the context, whose interface points to it.
    std::unique_ptr<State> fState;
    sk_sp<GrDirectContext> fContext;
    int                    fPrograms = 0;
};

void check_halves(skiatest::Reporter* reporter, SkSurface* surface, SkColor left, SkColor right) {
    SkBitmap bitmap;
    bitmap.allocN32Pixels(SlowCompiles::kSize, SlowCompiles::kSize);
    REPORTER_ASSERT(reporter, surface->readPixels(bitmap, 0, 0));
    const SkColor actualLeft = bitmap.getColor(2, 2);
    const SkColor actualRight = bitmap.getColor(SlowCompiles::kSize - 3, 2);
    REPORTER_ASSERT(reporter, actualLeft == left, "left: %08x, not %08x", actualLeft, left);
    REPORTER_ASSERT(reporter, actualRight == right, "right: %08x, not %08x", actualRight, right);
}

SkPaint fill_paint(SkColor color) {
    SkPaint paint;
    paint.setColor(color);
    return paint;
}

}  // namespace

#define DEF_TRY_FLUSH_TEST(name, reporter, slow)                                               \
    static void name##_body(skiatest::Reporter*, SlowCompiles&);                               \
    DEF_GANESH_TEST_FOR_GL_CONTEXT(name, reporter, ctxInfo, CtsEnforcement::kNever) {          \
        {                                                                                      \
            SlowCompiles slow(ctxInfo);                                                        \
            if (slow.context()) {                                                              \
                name##_body(reporter, slow);                                                   \
            }                                                                                  \
        }                                                                                      \
        ctxInfo.directContext()->resetContext();                                               \
    }                                                                                          \
    static void name##_body(skiatest::Reporter* reporter, SlowCompiles& slow)

DEF_TRY_FLUSH_TEST(TryFlush_ReturnsFalseUntilCompiled, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> surface = slow.makeSurface();

    slow.hold();
    slow.fillWithNewProgram(surface.get(), SK_ColorRED, SlowCompiles::All());
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
    slow.finish();
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(surface.get()));
    REPORTER_ASSERT(reporter, slow.waits() == 0);
    slow.release();
    check_halves(reporter, surface.get(), SK_ColorRED, SK_ColorRED);
}

DEF_TRY_FLUSH_TEST(TryFlush_FlushWaits, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> surface = slow.makeSurface();

    slow.hold();
    slow.fillWithNewProgram(surface.get(), SK_ColorRED, SlowCompiles::All());
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
    context->flushAndSubmit();
    REPORTER_ASSERT(reporter, slow.waits() > 0);
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(surface.get()));
    slow.release();
    check_halves(reporter, surface.get(), SK_ColorRED, SK_ColorRED);
}

// Neither the held work of one surface nor the new work of another holds the other up.
DEF_TRY_FLUSH_TEST(TryFlush_SurfacesAreIndependent, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> held = slow.makeSurface();
    sk_sp<SkSurface> other = slow.makeSurface();

    slow.hold();
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(other.get()));
    slow.fillWithNewProgram(held.get(), SK_ColorRED, SlowCompiles::All());
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(other.get()));
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(held.get()));

    slow.finish();
    slow.fillWithNewProgram(other.get(), SK_ColorBLUE, SlowCompiles::All());
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(held.get()));
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(other.get()));
    REPORTER_ASSERT(reporter, slow.waits() == 0);
    slow.release();
    check_halves(reporter, held.get(), SK_ColorRED, SK_ColorRED);
    check_halves(reporter, other.get(), SK_ColorBLUE, SK_ColorBLUE);
}

DEF_TRY_FLUSH_TEST(TryFlush_LaterDrawsStayOnTop, reporter, slow) {
    GrDirectContext* context = slow.context();
    for (bool newProgram : {false, true}) {
        sk_sp<SkSurface> surface = slow.makeSurface();
        sk_sp<SkSurface> other = slow.makeSurface();

        slow.hold();
        slow.fillWithNewProgram(surface.get(), SK_ColorRED, SlowCompiles::All());
        REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
        slow.finish();
        if (newProgram) {
            slow.fillWithNewProgram(surface.get(), SK_ColorGREEN, SlowCompiles::Right());
            // What was held is flushed, and the new draw held in turn.
            REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
            REPORTER_ASSERT(reporter, slow.waits() == 0);
        } else {
            surface->getCanvas()->drawRect(SlowCompiles::Right(), fill_paint(SK_ColorGREEN));
        }
        slow.release();
        // Flushing another surface flushes everything recorded, so what it depends on goes first.
        other->getCanvas()->clear(SK_ColorBLUE);
        context->flushAndSubmit(other.get());
        check_halves(reporter, surface.get(), SK_ColorRED, SK_ColorGREEN);
    }
}

DEF_TRY_FLUSH_TEST(TryFlush_DrawsOfAHeldSurface, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> source = slow.makeSurface();
    sk_sp<SkSurface> dest = slow.makeSurface();

    slow.hold();
    slow.fillWithNewProgram(source.get(), SK_ColorRED, SlowCompiles::All());
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(source.get()));
    dest->getCanvas()->drawImage(source->makeImageSnapshot(), 0, 0);
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(dest.get()));
    REPORTER_ASSERT(reporter, slow.waits() == 0);
    slow.release();
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(dest.get()));
    check_halves(reporter, dest.get(), SK_ColorRED, SK_ColorRED);
}

// A held draw samples the surface itself once the snapshot it was recorded with is gone, as nothing
// then has the surface copied when it is written.
DEF_TRY_FLUSH_TEST(TryFlush_HeldReadsComeBeforeLaterWrites, reporter, slow) {
    GrDirectContext* context = slow.context();
    enum class Flush { kSource, kOther, kTryOther };
    for (Flush flush : {Flush::kSource, Flush::kOther, Flush::kTryOther}) {
        sk_sp<SkSurface> source = slow.makeSurface(SK_ColorRED);
        sk_sp<SkSurface> dest = slow.makeSurface();
        sk_sp<SkSurface> other = slow.makeSurface();

        slow.hold();
        dest->getCanvas()->drawImage(source->makeImageSnapshot(), 0, 0);
        slow.fillWithNewProgram(dest.get(), SK_ColorGREEN, SlowCompiles::Right());
        REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(dest.get()));
        slow.release();

        source->getCanvas()->drawRect(SlowCompiles::All(), fill_paint(SK_ColorBLUE));
        other->getCanvas()->clear(SK_ColorWHITE);
        switch (flush) {
            case Flush::kSource:   context->flushAndSubmit(source.get());                 break;
            case Flush::kOther:    context->flushAndSubmit(other.get());                  break;
            case Flush::kTryOther: std::ignore = context->tryFlushAndSubmit(other.get()); break;
        }
        REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(dest.get()));
        check_halves(reporter, dest.get(), SK_ColorRED, SK_ColorGREEN);
        check_halves(reporter, source.get(), SK_ColorBLUE, SK_ColorBLUE);
    }
}

// Masks are cached, so a mask that only held tasks fill can be drawn by tasks recorded later.
static void test_shared_mask(skiatest::Reporter* reporter,
                             SlowCompiles& slow,
                             const SkPaint& maskPaint) {
    GrDirectContext* context = slow.context();
    // Masks up to 64 pixels are blurred on the CPU.
    static constexpr int kMaskedSize = 128;
    const SkPath path =
            SkPathBuilder().moveTo(12, 12).lineTo(118, 20).lineTo(70, 110).close().detach();
    auto draw = [&](SkSurface* surface) { surface->getCanvas()->drawPath(path, maskPaint); };

    sk_sp<SkSurface> first = slow.makeSurface(SK_ColorWHITE, kMaskedSize);
    sk_sp<SkSurface> second = slow.makeSurface(SK_ColorWHITE, kMaskedSize);
    slow.hold();
    draw(first.get());
    slow.fillWithNewProgram(first.get(), SK_ColorGREEN, SkRect::MakeWH(1, 1));
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(first.get()));
    draw(second.get());
    slow.release();
    context->flushAndSubmit(second.get());
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(first.get()));

    context->freeGpuResources();
    sk_sp<SkSurface> expected = slow.makeSurface(SK_ColorWHITE, kMaskedSize);
    draw(expected.get());
    auto read = [&](SkSurface* surface) {
        SkBitmap bitmap;
        bitmap.allocN32Pixels(kMaskedSize, kMaskedSize);
        REPORTER_ASSERT(reporter, surface->readPixels(bitmap, 0, 0));
        return bitmap;
    };
    const SkBitmap expectedPixels = read(expected.get());
    REPORTER_ASSERT(reporter, expectedPixels.getColor(64, 40) != SK_ColorWHITE);
    for (SkSurface* surface : {first.get(), second.get()}) {
        const SkBitmap pixels = read(surface);
        int different = 0;
        for (int y = 1; y < kMaskedSize; ++y) {
            for (int x = 1; x < kMaskedSize; ++x) {
                different += pixels.getColor(x, y) != expectedPixels.getColor(x, y);
            }
        }
        REPORTER_ASSERT(reporter, !different, "%d pixels differ", different);
    }
}

// The GPU fills the mask, which draws reach through a stand-in proxy.
DEF_TRY_FLUSH_TEST(TryFlush_SharedBlurMask, reporter, slow) {
    SkPaint paint = fill_paint(SK_ColorRED);
    paint.setAntiAlias(true);
    paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 3));
    test_shared_mask(reporter, slow, paint);
}

// The CPU fills the mask on another thread, and the first flush that uses it uploads it.
DEF_GANESH_TEST_FOR_GL_CONTEXT(TryFlush_SharedDeferredMask,
                               reporter,
                               ctxInfo,
                               CtsEnforcement::kNever) {
    std::unique_ptr<SkExecutor> executor = SkExecutor::MakeFIFOThreadPool(1);
    GrContextOptions options;
    options.fExecutor = executor.get();
    options.fGpuPathRenderers = GpuPathRenderers::kNone;
    {
        SlowCompiles slow(ctxInfo, options);
        if (slow.context()) {
            SkPaint paint = fill_paint(SK_ColorRED);
            paint.setAntiAlias(true);
            test_shared_mask(reporter, slow, paint);
        }
    }
    ctxInfo.directContext()->resetContext();
}

// The context keeps held work once its surface is gone, and drops it when it goes itself.
DEF_TRY_FLUSH_TEST(TryFlush_HeldWorkOutlivesItsSurface, reporter, slow) {
    GrDirectContext* context = slow.context();
    slow.hold();
    for (bool flush : {true, false}) {
        sk_sp<SkSurface> surface = slow.makeSurface();
        slow.fillWithNewProgram(surface.get(), SK_ColorRED, SlowCompiles::All());
        REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
        surface.reset();
        if (flush) {
            context->flushAndSubmit();
        }
    }
}

// The surface a display list is replayed into is not a target of the list's tasks.
DEF_TRY_FLUSH_TEST(TryFlush_ReplayedDisplayList, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> source = slow.makeSurface(SK_ColorRED);
    sk_sp<SkSurface> dest = slow.makeSurface();
    sk_sp<SkSurface> other = slow.makeSurface();

    GrSurfaceCharacterization characterization;
    if (!source->characterize(&characterization)) {
        return;
    }
    GrDeferredDisplayListRecorder recorder(characterization);
    recorder.getCanvas()->clear(SK_ColorBLUE);
    sk_sp<GrDeferredDisplayList> displayList = recorder.detach();

    slow.hold();
    dest->getCanvas()->drawImage(source->makeImageSnapshot(), 0, 0);
    slow.fillWithNewProgram(dest.get(), SK_ColorGREEN, SlowCompiles::Right());
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(dest.get()));

    // Recorded with a program still compiling, the replay is flushed rather than held.
    REPORTER_ASSERT(reporter, skgpu::ganesh::DrawDDL(source, displayList));
    slow.fillWithNewProgram(other.get(), SK_ColorWHITE, SlowCompiles::All());
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(other.get()));
    slow.release();
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(dest.get()));
    check_halves(reporter, dest.get(), SK_ColorRED, SK_ColorGREEN);
    check_halves(reporter, source.get(), SK_ColorBLUE, SK_ColorBLUE);
}

DEF_TRY_FLUSH_TEST(TryFlush_AbandonedContext, reporter, slow) {
    GrDirectContext* context = slow.context();
    sk_sp<SkSurface> surface = slow.makeSurface();
    slow.hold();
    slow.fillWithNewProgram(surface.get(), SK_ColorRED, SlowCompiles::All());
    REPORTER_ASSERT(reporter, !context->tryFlushAndSubmit(surface.get()));
    context->abandonContext();
    REPORTER_ASSERT(reporter, context->tryFlushAndSubmit(surface.get()));
}
