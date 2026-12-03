// MuPDF reports errors with setjmp/longjmp (fz_try/fz_catch), which skips
// C++ destructors. So this file keeps to plain C types: nothing with a
// destructor may live in a scope that fz_try can jump out of.

#include "appearance.h"

extern "C" {
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
}

#include <cstdio>

namespace {
void quiet(void *, const char *)
{
}

// Whether a page has an ink annotation without an appearance stream. Looks at
// the page dictionary only, which is far cheaper than loading the page.
bool needsInkAppearance(fz_context *ctx, pdf_obj *page)
{
    pdf_obj *annots = pdf_dict_get(ctx, page, PDF_NAME(Annots));
    for (int i = 0, n = pdf_array_len(ctx, annots); i < n; ++i) {
        pdf_obj *annot = pdf_array_get(ctx, annots, i);
        if (pdf_name_eq(ctx, pdf_dict_get(ctx, annot, PDF_NAME(Subtype)), PDF_NAME(Ink))
            && !pdf_is_dict(ctx, pdf_dict_get(ctx, annot, PDF_NAME(AP)))) {
            return true;
        }
    }
    return false;
}
} // namespace

bool addInkAppearances(const char *path, const char *password, char *error, std::size_t errorSize)
{
    fz_context *ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (!ctx) {
        std::snprintf(error, errorSize, "Cannot start MuPDF.");
        return false;
    }
    fz_set_warning_callback(ctx, quiet, nullptr);
    fz_set_error_callback(ctx, quiet, nullptr);

    pdf_document *doc = nullptr;
    pdf_page *page = nullptr;
    bool ok = false;
    fz_var(doc);
    fz_var(page);
    fz_var(ok);
    fz_try(ctx)
    {
        doc = pdf_open_document(ctx, path);
        if (pdf_needs_password(ctx, doc) && !pdf_authenticate_password(ctx, doc, password ? password : "")) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "wrong password");
        }
        bool changed = false;
        for (int i = 0, n = pdf_count_pages(ctx, doc); i < n; ++i) {
            if (!needsInkAppearance(ctx, pdf_lookup_page_obj(ctx, doc, i))) {
                continue;
            }
            page = pdf_load_page(ctx, doc, i);
            for (pdf_annot *annot = pdf_first_annot(ctx, page); annot; annot = pdf_next_annot(ctx, annot)) {
                if (pdf_annot_type(ctx, annot) == PDF_ANNOT_INK && !pdf_is_dict(ctx, pdf_dict_get(ctx, pdf_annot_obj(ctx, annot), PDF_NAME(AP)))) {
                    pdf_dirty_annot(ctx, annot);
                    pdf_update_annot(ctx, annot);
                    changed = true;
                }
            }
            pdf_drop_page(ctx, page);
            page = nullptr;
        }
        if (changed) {
            if (!pdf_can_be_saved_incrementally(ctx, doc)) {
                fz_throw(ctx, FZ_ERROR_ARGUMENT, "the file cannot be updated incrementally");
            }
            pdf_write_options opts = pdf_default_write_options;
            opts.do_incremental = 1;
            pdf_save_document(ctx, doc, path, &opts);
        }
        ok = true;
    }
    fz_always(ctx)
    {
        pdf_drop_page(ctx, page);
        pdf_drop_document(ctx, doc);
    }
    fz_catch(ctx)
    {
        std::snprintf(error, errorSize, "%s", fz_caught_message(ctx));
    }
    fz_drop_context(ctx);
    return ok;
}
