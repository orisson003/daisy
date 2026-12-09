/* wine-mono PresentationNative loline.c (MIT), unchanged but for its includes: WPF's Line Services and page
   formatter for a WPF program (managed builds only; native programs have no WPF). */
#ifdef DAISY_MANAGED
#include <stdio.h>

#include "wmpn/loservice.h"
#include "wmpn/wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(loline);

struct ObjDim
{
    struct LsHeights    heightsRef;
    struct LsHeights    heightsPres;
    INT                 dur;
};

typedef enum LsErr WINAPI (*InlineFormat)(
        void *                      pols,               // Line Layout context
        void *                      plsrun,             // plsrun
        INT                         lscpInline,         // first cp of the run
        INT                         currentPosition,    // inline's current pen location in text direction
        INT                         rightMargin,        // right margin
        struct ObjDim *             pobjDim,            // object dimension
        INT *                       fFirstRealOnLine,   // is this run the first in line; logically boolean
        INT *                       fPenPositionUsed,   // is pen position used to format object; logically boolean
        enum LsBrkCond *            breakBefore,        // break condition before this object
        enum LsBrkCond *            breakAfter          // break condition after this object
        );

typedef enum LsErr WINAPI (*InlineDraw)(
        void *                      pols,               // Line Layout context
        void *                      plsrun,             // plsrun
        struct LSPOINT *            runOrigin,          // pen position at which to render the object
        enum LsTFlow                textFlow,           // text flow direction
        INT                         runWidth            // object width
        );

struct InlineInit
{
    UINT             dwVersion;
    InlineFormat     pfnFormat;
    InlineDraw       pfnDraw;
};

enum Type
{
    TextType,
    InlineObjectType,
};

struct RunData
{
    enum Type type;
    INT start_cp;
    void *run;
    INT num_chars;
    INT num_glyphs;
    INT width;
};

struct LoLine
{
    struct LoContext *ploc;
    struct LSPOINT pt;
    INT x_offset;
    struct RunData *run_data;
    UINT num_runs;
    WCHAR *text;
    UINT num_chars;
    INT *char_advance;
    INT *glyph_advance;
    USHORT *cluster_map;
    USHORT *glyph_map;
    struct GlyphOffset *glyph_offset;
    BOOL reversed;
};

static BOOL apply_line_break(struct LoLine *loline, WCHAR wchSpace)
{
    struct RunData *run_data;
    BOOL break_done = FALSE;
    INT len, i, idx = 0;

    if (loline->num_runs)
    {
        len = loline->num_chars;
        while (len)
        {
            if (loline->text[len-1] == wchSpace)
                break;
            len--;
        }

        if (len)
        {
            /* We found whitespace, so now we need to find the run with this whitespace and adjust it.
             * We also need to remove any run that occurred after.
             */
            loline->num_chars = len;
            for (i = 0; i < loline->num_runs; i++)
            {
                run_data = loline->run_data + i;
                if (len > idx && len <= idx + run_data->num_chars)
                {
                    /* We have found our run */
                    loline->num_runs = i + 1;
                    for (i = len; i < idx + run_data->num_chars; i++)
                        run_data->width -= loline->char_advance[i];
                    run_data->num_chars = len - idx;
                    break;
                }
                idx += run_data->num_chars;
            }
            break_done = TRUE;
        }
    }

    return break_done;
}

static BOOL adjust_glyph_capacity(struct LoLine *loline, USHORT **ret_glyph_prop, UINT max_glyphs)
{
    struct GlyphOffset *glyph_offset;
    USHORT *glyph_prop, *glyph_map;
    INT *glyph_advance;

    if ((glyph_prop = realloc(*ret_glyph_prop, max_glyphs * sizeof(*glyph_prop))))
        *ret_glyph_prop = glyph_prop;
    else
        return FALSE;

    if ((glyph_advance = realloc(loline->glyph_advance, max_glyphs * sizeof(*glyph_advance))))
        loline->glyph_advance = glyph_advance;
    else
        return FALSE;

    if ((glyph_map = realloc(loline->glyph_map, max_glyphs * sizeof(*glyph_map))))
        loline->glyph_map = glyph_map;
    else
        return FALSE;

    if ((glyph_offset = realloc(loline->glyph_offset, max_glyphs * sizeof(*glyph_offset))))
        loline->glyph_offset = glyph_offset;
    else
        return FALSE;

    return TRUE;
}

static enum LsErr get_glyphs(struct LoLine *loline)
{
    INT i, j, char_idx, glyph_idx, glyph_count, max_glyphs;
    USHORT *glyph_prop = NULL, *char_prop;
    struct RunData *run_data;
    enum LsErr lserr = None;
    INT *alone;
    BOOL used;

    alone = calloc(loline->num_chars, sizeof(*alone));
    char_prop = calloc(loline->num_chars, sizeof(*char_prop));

    /* These allocations will be freed when loline is freed, even on error */
    loline->cluster_map = calloc(loline->num_chars, sizeof(*loline->cluster_map));

    max_glyphs = 3 * loline->num_chars / 2 + 16;
    if (!alone || !char_prop || !loline->cluster_map || !adjust_glyph_capacity(loline, &glyph_prop, max_glyphs))
    {
        lserr = OutOfMemory;
        goto error;
    }

    char_idx = 0;
    glyph_idx = 0;

    /* TODO: There is room for optimisation here. These calls can handle multiple runs in a single call, however, they expect the same font
     * size to be used (and possibly other properties too). So for now, we just make one call per run.
     */
    for (i = 0; i < loline->num_runs; i++)
    {
        run_data = loline->run_data + i;

        if (run_data->type != TextType)
            continue;

        /* Some fonts seem to fail this call. In which case we will fallback to DrawTextRun */
        if (loline->ploc->lscbkRedef.pfnGetGlyphsRedefined(loline, &run_data->run, &run_data->num_chars, 1,
                    &loline->text[char_idx], run_data->num_chars, lstflowDefault, &loline->glyph_map[glyph_idx],
                    glyph_prop, max_glyphs - glyph_idx, &used, &loline->cluster_map[char_idx],
                    char_prop, alone, &glyph_count) < 0)
            goto skip_glyphs;

        if (!used)
        {
            max_glyphs = max(max_glyphs * 2, glyph_idx + glyph_count);
            if (!adjust_glyph_capacity(loline, &glyph_prop, max_glyphs))
            {
                lserr = OutOfMemory;
                goto error;
            }

            /* retry GetGlyphsRedefined() */
            i--;
            continue;
        }
        run_data->num_glyphs = glyph_count;

        if ((lserr = loline->ploc->contextInfo.pfnGetGlyphPositions(loline, &run_data->run, &run_data->num_chars, 1,
                    Presentation, &loline->text[char_idx], &loline->cluster_map[char_idx], char_prop,
                    run_data->num_chars, &loline->glyph_map[glyph_idx], glyph_prop, glyph_count, lstflowDefault,
                    &loline->glyph_advance[glyph_idx], &loline->glyph_offset[glyph_idx])) < 0)
            goto error;

        /* Recalculate the runs width */
        run_data->width = 0;

        for (j = 0; j < run_data->num_glyphs; j++)
            run_data->width += loline->glyph_advance[glyph_idx + j];

skip_glyphs:
        char_idx += run_data->num_chars;
        glyph_idx += run_data->num_glyphs;
    }

error:
    free(alone);
    free(glyph_prop);
    free(char_prop);

    return lserr;
}

enum LsErr WINAPI LoCreateLine(struct LoContext* ploc, INT cp, INT ccpLim, INT durColumn, UINT dwLineFlags,
        void* pInputBreakRec, struct LsLInfo* plslinfo, struct LoLine** pploline, INT* maxDepth, struct LsLineWidths* lineWidths)
{
    BOOL bufused, ishidden, eol = FALSE;
    enum LsEndRes endr = endrEndPara;
    struct LsLineProps line_props;
    struct RunData *run_data;
    INT total_width, chars;
    struct LoLine *loline;
    struct LsTxM metrics;
    WCHAR *text_pointer;
    struct LsChp lschp;
    struct LsPap pap;
    INT max_runs = 4;
    enum LsErr lserr;
    void *curr_run;
    INT max_chars;
    WCHAR *text;
    INT len;
    INT i;

    max_chars = ploc->contextInfo.cEstimatedCharsPerLine;
    loline = *pploline = calloc(1, sizeof(*loline));
    text = calloc(max_chars, sizeof(*text));

    if (!loline || !text)
        goto out_of_memory;

    loline->ploc = ploc;
    loline->run_data = calloc(max_runs, sizeof(*loline->run_data));
    loline->text = text;
    loline->char_advance = calloc(max_chars, sizeof(*loline->char_advance));

    if (!loline->run_data || !loline->char_advance)
        goto out_of_memory;

    if ((lserr = ploc->contextInfo.pfnFetchPap(ploc, cp, &pap)) < 0)
        goto error;

    /* This is an auto numbering run */
    if (pap.grpf & fFmiAnm)
    {
        struct LsChp chp, chpAddedChar;
        void *plsrun, *plsrunAddedChar;
        INT word95, anm_offset, width;
        enum LsKAlign alignment;
        USHORT addedChar;

        if ((lserr = ploc->contextInfo.pfnGetAutoNumberInfo(ploc, &alignment, &chp, &plsrun, &addedChar,
                        &chpAddedChar, &plsrunAddedChar, &word95, &anm_offset, &width)) < 0)
            goto error;
        /* The cp in an auto numbering run is always negative. This is used to determine that the marker store
         * should be used (see the StoreFrom method in FullTextState) */
        cp -= 0x7FFFFFFF;
    }

    do
    {
        if ((lserr = ploc->contextInfo.pfnFetchLineProps(ploc, cp, !loline->num_runs, &line_props)) < 0)
            goto error;

        if (!loline->num_runs)
        {
            loline->x_offset = lineWidths->upStartMainText = line_props.durLeft;
            durColumn -= line_props.durLeft;
        }

        if ((lserr = ploc->lscbkRedef.pfnFetchRunRedefined(ploc, cp, 0, NULL, text + loline->num_chars,
                        max_chars - loline->num_chars, &bufused,
                        &text_pointer, &len, &ishidden, &lschp, &curr_run)) < 0)
            goto error;

        if (bufused)
        {
            /* GetRunCharWidths will only ever return at most, one character that doesn't fully fit within the maximum width allowance */
            if ((lserr = ploc->contextInfo.pfnGetRunCharWidths(loline, curr_run, Presentation, text + loline->num_chars,
                            len, durColumn, lstflowDefault, loline->char_advance + loline->num_chars, &total_width, &chars)) < 0)
                goto error;

            if (pap.grpf & fFmiApplyBreakingRules && total_width > durColumn)
            {
                INT orig_width = total_width;

                eol = TRUE;
                endr = endrNormal;
                len = chars;

                /* We have exceeded the available column space and we need to apply line breaking.
                 * We will work backwards within the current run until we find whitespace on which to break.
                 */
                while (len)
                {
                    if (text[loline->num_chars+len-1] == ploc->contextInfo.wchSpace)
                        break;
                    len--;
                    total_width -= loline->char_advance[loline->num_chars+len];
                }

                /* If no whitespace was found */
                if (!len)
                {
                    /* We'll attempt the line break logic over the rest of the line */
                    if (apply_line_break(loline, ploc->contextInfo.wchSpace))
                    {
                        run_data = loline->run_data + loline->num_runs - 1;
                        cp = run_data->start_cp + run_data->num_chars;
                        break;
                    }

                    /* Otherwise we'll just remove the last character (unless there's only one, and then we'll just keep it) */
                    len = chars;
                    total_width = orig_width;

                    if (loline->num_chars + len > 1)
                    {
                        len--;
                        total_width -= loline->char_advance[loline->num_chars+len];
                    }
                }
                chars = len;

                /* We don't want to add a run with zero chars */
                if (!chars)
                    break;
            }

            if (loline->num_runs == max_runs)
            {
                max_runs *= 2;
                run_data = realloc(loline->run_data, sizeof(*loline->run_data) * max_runs);

                if (!run_data)
                    goto out_of_memory;

                loline->run_data = run_data;
            }

            if (pap.grpf & fFmiAnm && !loline->num_runs)
                loline->x_offset = line_props.durLeft - total_width;

            run_data = loline->run_data + loline->num_runs;
            run_data->type = TextType;
            run_data->start_cp = cp;
            run_data->run = curr_run;
            run_data->num_chars = chars;
            run_data->num_glyphs = 0;
            run_data->width = total_width;
            durColumn -= total_width;
            loline->num_runs++;
            loline->num_chars += chars;
        }
        else if (text_pointer)
        {
            eol = text_pointer[0] == ploc->contextInfo.wchEndPara1 || text_pointer[0] == ploc->contextInfo.wchEndLineInPara;

            /* 0xfffc can indicate a reverse or an inline object */
            if (text_pointer[0] == 0xfffc && lschp.idObj == oidInlineObject)
            {
                enum LsBrkCond break_before, break_after;
                struct InlineInit inline_init;
                struct ObjDim obj_dim;
                INT first, pen;

                if ((lserr = ploc->contextInfo.pfnGetObjectHandlerInfo(ploc, 1, &inline_init)) < 0)
                    goto error;

                if ((lserr = inline_init.pfnFormat(ploc, curr_run, cp, loline->num_chars, durColumn, &obj_dim,
                                &first, &pen, &break_before, &break_after)) < 0)
                    goto error;

                plslinfo->dvpAscent = max(plslinfo->dvrAscent, obj_dim.heightsPres.dvAscent);
                plslinfo->dvpDescent = max(plslinfo->dvrDescent, obj_dim.heightsPres.dvDescent);
                plslinfo->dvpMultiLineHeight = max(plslinfo->dvrMultiLineHeight, obj_dim.heightsPres.dvMultiLineHeight);

                plslinfo->dvrAscent = max(plslinfo->dvrAscent, obj_dim.heightsRef.dvAscent);
                plslinfo->dvrDescent = max(plslinfo->dvrDescent, obj_dim.heightsRef.dvDescent);
                plslinfo->dvrMultiLineHeight = max(plslinfo->dvrMultiLineHeight, obj_dim.heightsRef.dvMultiLineHeight);

                if (loline->num_runs == max_runs)
                {
                    max_runs *= 2;
                    run_data = realloc(loline->run_data, sizeof(*loline->run_data) * max_runs);

                    if (!run_data)
                        goto out_of_memory;

                    loline->run_data = run_data;
                }

                run_data = loline->run_data + loline->num_runs;
                run_data->type = InlineObjectType;
                run_data->start_cp = cp;
                run_data->run = curr_run;
                run_data->num_chars = 0;
                run_data->num_glyphs = 0;
                run_data->width = obj_dim.dur;
                loline->num_runs++;
                if (pap.grpf & fFmiApplyBreakingRules && obj_dim.dur > durColumn)
                {
                    eol = TRUE;
                    endr = endrNormal;
                    run_data->width = durColumn;
                }
                durColumn -= obj_dim.dur;
            }
            else if (text_pointer[0] == 0xfffc && lschp.idObj == oidReverse)
            {
                loline->reversed = TRUE;
            }
            else if (text_pointer[0] == 0xfffc)
            {
                WINE_FIXME("Unhandled idObj %d", lschp.idObj);
            }

            /* If there are no runs in this line, we still need to calculate its height */
            if (eol && !loline->num_runs)
            {
                ploc->contextInfo.pfnGetRunTextMetrics(ploc, curr_run, Presentation, lstflowDefault, &metrics);
                plslinfo->dvpAscent = metrics.dvAscent;
                plslinfo->dvpDescent = metrics.dvDescent;
                plslinfo->dvpMultiLineHeight = metrics.dvMultiLineHeight;

                ploc->contextInfo.pfnGetRunTextMetrics(loline, curr_run, Reference, lstflowDefault, &metrics);
                plslinfo->dvrAscent = metrics.dvAscent;
                plslinfo->dvrDescent = metrics.dvDescent;
                plslinfo->dvrMultiLineHeight = metrics.dvMultiLineHeight;
            }
        }
        else
        {
            INT *char_advance;

            /* We need to allocate more memory to fit the entire text */
            max_chars = loline->num_chars + len;
            text = realloc(loline->text, max_chars * sizeof(*text));
            if (!text)
            {
                text = loline->text;
                goto out_of_memory;
            }
            loline->text = text;

            char_advance = realloc(loline->char_advance, max_chars * sizeof(*loline->char_advance));
            if (!char_advance)
                goto out_of_memory;

            loline->char_advance = char_advance;
        }

        if (bufused || text_pointer)
            cp += len;
    }
    while (!eol);

    /* Attempt to get the glpyhs required for DrawGlyphs */
    if ((lserr = get_glyphs(loline)) < 0)
        goto error;

    lineWidths->upLimLine = lineWidths->upStartMainText;

    for (i = 0; i < loline->num_runs; i++)
    {
        run_data = loline->run_data + i;

        lineWidths->upLimLine += run_data->width;

        if (run_data->type != TextType)
            continue;

        ploc->contextInfo.pfnGetRunTextMetrics(ploc, run_data->run, Presentation, lstflowDefault, &metrics);
        plslinfo->dvpAscent = max(plslinfo->dvpAscent, metrics.dvAscent);
        plslinfo->dvpDescent = max(plslinfo->dvpDescent, metrics.dvDescent);
        plslinfo->dvpMultiLineHeight = max(plslinfo->dvpMultiLineHeight, metrics.dvMultiLineHeight);

        ploc->contextInfo.pfnGetRunTextMetrics(loline, run_data->run, Reference, lstflowDefault, &metrics);
        plslinfo->dvrAscent = max(plslinfo->dvrAscent, metrics.dvAscent);
        plslinfo->dvrDescent = max(plslinfo->dvrDescent, metrics.dvDescent);
        plslinfo->dvrMultiLineHeight = max(plslinfo->dvrMultiLineHeight, metrics.dvMultiLineHeight);
    }

    lineWidths->upMinLimLine = lineWidths->upStartTrailing = lineWidths->upLimLine;

    if (loline->num_chars && loline->run_data[loline->num_runs-1].type == TextType)
    {
        run_data = loline->run_data + loline->num_runs - 1;

        len = loline->num_chars - 1;

        /* the start trailing width does not include whitespace */
        for (i = run_data->num_chars - 1; i >= 0 && text[len] == ' '; i--)
            lineWidths->upStartTrailing -= loline->char_advance[len--];
    }

    lineWidths->upMinStartTrailing = lineWidths->upStartTrailing;

    plslinfo->cpLimToContinue = plslinfo->cpLimToStay = cp;
    plslinfo->endr = endr;
    *maxDepth = 1;

    return None;

out_of_memory:
    lserr = OutOfMemory;

error:
    free(text);

    if (loline)
    {
        free(loline->run_data);
        free(loline->char_advance);
        free(loline->glyph_advance);
        free(loline->glyph_offset);
        free(loline->glyph_map);
        free(loline->cluster_map);
        free(loline);
    }

    *pploline = NULL;

    return lserr;
}

enum LsErr WINAPI LoDisposeLine(struct LoLine* ploline, BOOL finalizing)
{
    free(ploline->run_data);
    free(ploline->text);
    free(ploline->char_advance);
    free(ploline->glyph_advance);
    free(ploline->cluster_map);
    free(ploline->glyph_map);
    free(ploline->glyph_offset);
    free(ploline);

    return None;
}

enum LsErr WINAPI LoDisplayLine(struct LoLine* ploline, struct LSPOINT* pt, UINT displayMode, struct LSRECT* clipRect)
{
    INT char_idx = 0, glyph_idx = 0, i;
    struct RunData *run_data;
    enum LsErr err = None;

    pt->x += ploline->x_offset;
    ploline->pt = *pt;

    if (ploline->reversed)
    {
        for (i = 0; i < ploline->num_runs; i++)
            pt->x += ploline->run_data[i].width;
        pt->x--;
    }

    for (i = 0; i < ploline->num_runs && err >= 0; i++)
    {
        run_data = ploline->run_data + i;

        if (run_data->type != TextType)
        {
            pt->x += run_data->width;
            continue;
        }

        /* If we have valid glyphs, we will preference DrawGlyphs over DrawTextRun */
        if (run_data->num_glyphs > 0)
            err = ploline->ploc->contextInfo.pfnDrawGlyphs(ploline, run_data->run, &ploline->text[char_idx],
                    &ploline->cluster_map[char_idx], NULL, run_data->num_chars, &ploline->glyph_map[glyph_idx],
                    &ploline->glyph_advance[glyph_idx], NULL, &ploline->glyph_offset[glyph_idx], NULL, NULL,
                    run_data->num_glyphs, lstflowDefault, displayMode, pt, NULL, 0, clipRect);
        else
            err = ploline->ploc->contextInfo.pfnDrawTextRun(ploline, run_data->run, pt, &ploline->text[char_idx],
                    &ploline->char_advance[char_idx], run_data->num_chars, lstflowDefault, 1, pt, NULL,
                    run_data->width, clipRect);

        char_idx += run_data->num_chars;
        glyph_idx += run_data->num_glyphs;
        if (ploline->reversed)
            pt->x -= run_data->width;
        else
            pt->x += run_data->width;
    }

    return err;
}

enum LsErr LoEnumLine(struct LoLine* loline, BOOL reverseOder, BOOL fGeometryneeded, struct LSPOINT *pt)
{
    INT i, char_idx, glyph_idx;
    struct RunData *run_data;
    enum LsErr lserr = None;
    BOOL glyph_run;

    char_idx = 0;
    glyph_idx = 0;
    for (i = 0; i < loline->num_runs; i++)
    {
        run_data = loline->run_data + i;
        glyph_run = !!run_data->num_glyphs;

        if (run_data->type == TextType)
        {
            if ((lserr = loline->ploc->contextInfo.pfnEnumText(loline, run_data->run, run_data->start_cp,
                    run_data->num_chars, loline->text + char_idx, run_data->num_chars, lstflowDefault,
                    FALSE, FALSE, pt, NULL /* pheights is not used */, run_data->width, glyph_run,
                    loline->char_advance + char_idx, loline->cluster_map + char_idx, NULL, /* characterProperties is not used */
                    loline->glyph_map + glyph_idx, loline->glyph_advance + glyph_idx, loline->glyph_offset + glyph_idx,
                    NULL, /*pGlyphProperties is not used */
                    run_data->num_glyphs)) < 0)
                break;
        }

        char_idx += run_data->num_chars;
        glyph_idx += run_data->num_glyphs;
        pt->x += run_data->width;
    }

    return lserr;
}

enum LsErr WINAPI LoQueryLinePointPcp(struct LoLine* ploline, struct LSPOINT* ptQuery, INT depthQueryMax,
        struct LsQSubInfo* pSubLineInfo, INT* actualDepthQuery, struct LsTextCell* lsTextCell)
{
    struct RunData *run_data = NULL;
    enum LsErr err = None;
    int i, x, cp, idx;

    lsTextCell->pointUvStartCell = ploline->pt;

    if (!ploline->num_runs)
        return None;

    x = ploline->pt.x;
    idx = 0;

    /* find the correct run */
    for (i = 0; i < ploline->num_runs; i++)
    {
        run_data = ploline->run_data + i;
        cp = run_data->start_cp;
        /* we'll break if we've found the right run or this is the last run */
        if (ptQuery->x < x + run_data->width || i + 1 == ploline->num_runs)
            break;

        x += run_data->width;
        idx += run_data->num_chars;
    }

    /* if text, we now need to find the correct character */
    if (run_data->type == TextType)
    {
        for (i = 0; i < run_data->num_chars; i++)
        {
            /* we'll break if we've found the right character or this is the last character */
            if (ptQuery->x < x + ploline->char_advance[idx] || i + 1 == run_data->num_chars)
                break;

            x += ploline->char_advance[idx++];
            cp++;
        }

        lsTextCell->dupCell = ploline->char_advance[idx];
    }
    else
    {
        lsTextCell->dupCell = run_data->width;
    }

    lsTextCell->pointUvStartCell.x = x;
    lsTextCell->lscpStartCell = lsTextCell->lscpEndCell = cp;
    lsTextCell->cCharsInCell = lsTextCell->cGlyphsInCell = (run_data->type == TextType);
    lsTextCell->pointUvStartCell.x = x;

    pSubLineInfo[0].lscpFirstSubLine = 1;
    pSubLineInfo[0].plsrun = run_data->run;

    *actualDepthQuery = 1;

    return err;
}

enum LsErr WINAPI LoQueryLineCpPpoint(struct LoLine* ploline, INT lscpQuery, INT depthQueryMax,
        struct LsQSubInfo* pSubLineInfo, INT* actualDepthQuery, struct LsTextCell* lsTextCell)
{
    struct RunData *run_data = ploline->run_data;
    int i, x, cp, idx;

    lsTextCell->pointUvStartCell = ploline->pt;

    if (!ploline->num_runs)
        return None;

    x = ploline->pt.x;
    idx = 0;

    /* find the correct run */
    for (i = 0; i < ploline->num_runs; i++)
    {
        run_data = ploline->run_data + i;
        cp = run_data->start_cp;
        /* we'll break if we've found the right run or this is the last run */
        if (i+1 == ploline->num_runs || lscpQuery < run_data[1].start_cp)
            break;

        x += run_data->width;
        idx += run_data->num_chars;
    }

    /* if text, we now need to find the correct character */
    if (run_data->type == TextType)
    {
        /* advance x and idx until we get to the right character */
        for (; cp < lscpQuery; cp++)
            x += ploline->char_advance[idx++];

        lsTextCell->dupCell = ploline->char_advance[idx];
    }
    else
    {
        lsTextCell->dupCell = run_data->width;
    }

    lsTextCell->pointUvStartCell.x = x;
    lsTextCell->lscpStartCell = lscpQuery;
    lsTextCell->lscpEndCell = lscpQuery;
    lsTextCell->cCharsInCell = lsTextCell->cGlyphsInCell = (run_data->type == TextType);

    pSubLineInfo[0].lscpFirstSubLine = 1;
    pSubLineInfo[0].plsrun = run_data->run;

    *actualDepthQuery = 1;

    return None;
}

#endif
