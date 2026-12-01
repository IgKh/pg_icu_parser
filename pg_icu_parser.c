/*
 * pg_icu_parser.c
 *
 * Copyright (c) 2022 Igor Khanin
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#include <postgres.h>

#include <fmgr.h>
#include <mb/pg_wchar.h>
#include <tsearch/ts_public.h>
#include <utils/elog.h>
#include <utils/guc.h>

#ifndef USE_ICU
#error Must build against PostgreSQL compiled with ICU support
#endif //USE_ICU

#include <unicode/ubrk.h>
#include <unicode/ucnv.h>
#include <unicode/utext.h>

//
// Output Token Categories
//
#define WORD_TOKEN     1
#define NUMBER_TOKEN   2
#define BLANK_TOKEN    3
#define KANA_TOKEN     4
#define IDEO_TOKEN     5

#define NUM_TOKENS     5

PG_MODULE_MAGIC;

void _PG_init(void);

PG_FUNCTION_INFO_V1(icuparser_lextype);
PG_FUNCTION_INFO_V1(icuparser_start);
PG_FUNCTION_INFO_V1(icuparser_nexttoken);
PG_FUNCTION_INFO_V1(icuparser_end);
PG_FUNCTION_INFO_V1(icuparser_headline);

typedef struct
{
    char*           orig_text;
    int32_t         text_len;
    UChar*          utf16;
    int32_t*        byte_offsets;
    UBreakIterator* iter;
    int32_t         token_start_byte;
}
ParserState;

static char *locale_guc = "";

void
_PG_init(void)
{
    DefineCustomStringVariable(
        "pg_icu_parser.locale",                        // name
        "ICU locale name to use in boundry analysis.", // short_desc
        NULL,                                          // long_desc
        &locale_guc,                                   // valueAddr
        "",                                            // bootValue
        PGC_USERSET,                                   // context
        0,                                             // flags
        NULL, NULL, NULL);                             // check_hook, assign_hook, show_hook

    EmitWarningsOnPlaceholders("pg_icu_parser");
}

Datum
icuparser_lextype(PG_FUNCTION_ARGS)
{
    LexDescr* descr = (LexDescr*)palloc(sizeof(LexDescr) * (NUM_TOKENS + 1));

    descr[0].lexid = WORD_TOKEN;
    descr[0].alias = pstrdup("word");
    descr[0].descr = pstrdup("Word, containing normal letters");

    descr[1].lexid = NUMBER_TOKEN;
    descr[1].alias = pstrdup("number");
    descr[1].descr = pstrdup("Numeric value");

    descr[2].lexid = BLANK_TOKEN;
    descr[2].alias = pstrdup("blank");
    descr[2].descr = pstrdup("Space and punctuation symbols");

    descr[3].lexid = KANA_TOKEN;
    descr[3].alias = pstrdup("kana");
    descr[3].descr = pstrdup("Word, composed of Japanese Kana characters");

    descr[4].lexid = IDEO_TOKEN;
    descr[4].alias = pstrdup("ideo");
    descr[4].descr = pstrdup("Ideographic characters");

    descr[5].lexid = 0;

    PG_RETURN_POINTER(descr);
}

static int32_t
convert_to_utf16(ParserState* state)
{
    int          encoding = GetDatabaseEncoding();
    const char*  name = get_encoding_name_for_icu(encoding);
    UErrorCode   rc = U_ZERO_ERROR;
    UConverter*  converter;
    int32_t      len;

    if (name == NULL) {
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("encoding \"%s\" not supported by ICU", pg_encoding_to_char(encoding))));
    }
    converter = ucnv_open(name, &rc);
    if (U_FAILURE(rc)) {
        ereport(ERROR, (errmsg("could not open ICU converter for %s: %s", name, u_errorName(rc))));
    }

    PG_TRY();
    {
        const char* source = state->orig_text;
        UChar*      target;

        ucnv_setToUCallBack(converter, UCNV_TO_U_CALLBACK_STOP, NULL, NULL, NULL, &rc);
        len = ucnv_toUChars(converter, NULL, 0, source, state->text_len, &rc);
        if (U_FAILURE(rc) && rc != U_BUFFER_OVERFLOW_ERROR) {
            ereport(ERROR, (errmsg("could not decode %s input: %s", name, u_errorName(rc))));
        }

        rc = U_ZERO_ERROR;
        ucnv_resetToUnicode(converter);
        state->utf16 = palloc(mul_size((Size)len + 1, sizeof(UChar)));
        state->byte_offsets = palloc(mul_size((Size)len + 1, sizeof(int32_t)));
        target = state->utf16;
        /* A single conversion buffer keeps every offset relative to orig_text. */
        ucnv_toUnicode(converter, &target, state->utf16 + len,
                       &source, state->orig_text + state->text_len,
                       state->byte_offsets, true, &rc);
        if (U_FAILURE(rc)) {
            ereport(ERROR, (errmsg("could not decode %s input: %s", name, u_errorName(rc))));
        }
        len = target - state->utf16;
        state->byte_offsets[len] = state->text_len;
    }
    PG_CATCH();
    {
        ucnv_close(converter);
        PG_RE_THROW();
    }
    PG_END_TRY();
    ucnv_close(converter);
    return len;
}

Datum
icuparser_start(PG_FUNCTION_ARGS)
{
    char* text     = (char*)PG_GETARG_POINTER(0);
    int   text_len = (int)PG_GETARG_INT32(1);

    ParserState* state;
    char*        locale;
    UText*       ut;
    UErrorCode   rc;

    state = (ParserState*)palloc0(sizeof(ParserState));

    locale = locale_guc;
    if (*locale == 0) {
        locale = "en";
    }

    rc = U_ZERO_ERROR;
    state->orig_text = text;
    state->text_len = text_len;
    if (GetDatabaseEncoding() == PG_UTF8) {
        ut = utext_openUTF8(NULL, text, text_len, &rc);
    }
    else {
        int32_t len = convert_to_utf16(state);
        ut = utext_openUChars(NULL, state->utf16, len, &rc);
    }
    if (U_FAILURE(rc)) {
        ereport(ERROR,
                (errmsg("could not load text into ICU UText object: %s",
                        u_errorName(rc))));
    }

    state->iter = ubrk_open(UBRK_WORD, locale, NULL, -1, &rc);
    if (U_FAILURE(rc)) {
        utext_close(ut);
        ereport(ERROR,
                (errmsg("could not create ICU word break iterator for locale %s: %s",
                        locale, u_errorName(rc))));
    }

    ubrk_setUText(state->iter, ut, &rc);
    if (U_FAILURE(rc)) {
        ubrk_close(state->iter);
        utext_close(ut);
        ereport(ERROR,
                (errmsg("could not load UText into ICU word break iterator for locale %s: %s",
                        locale, u_errorName(rc))));
    }

    // The iterator makes a shallow clone of the UText, so there is no need to
    // keep it around as long as the original text is kept.
    utext_close(ut);

    ubrk_first(state->iter);

    PG_RETURN_POINTER(state);
}

static int
convert_token_type(int32_t icu_type)
{
    if (icu_type >= UBRK_WORD_LETTER && icu_type < UBRK_WORD_LETTER_LIMIT) {
        return WORD_TOKEN;
    }
    if (icu_type >= UBRK_WORD_NUMBER && icu_type < UBRK_WORD_NUMBER_LIMIT) {
        return NUMBER_TOKEN;
    }
    if (icu_type >= UBRK_WORD_KANA && icu_type < UBRK_WORD_KANA_LIMIT) {
        return KANA_TOKEN;
    }
    if (icu_type >= UBRK_WORD_IDEO && icu_type < UBRK_WORD_IDEO_LIMIT) {
        return IDEO_TOKEN;
    }
    return BLANK_TOKEN;
}

Datum
icuparser_nexttoken(PG_FUNCTION_ARGS)
{
    ParserState* state         = (ParserState*)PG_GETARG_POINTER(0);
    char**       out_token     = (char**)PG_GETARG_POINTER(1);
    int*         out_token_len = (int*)PG_GETARG_POINTER(2);

    int32_t end = ubrk_next(state->iter);
    int32_t end_byte = end;

    if (end == UBRK_DONE) {
        PG_RETURN_INT32(0);
    }

    if (state->byte_offsets != NULL) {
        int32_t previous = state->byte_offsets[end - 1];
        end_byte = state->byte_offsets[end];
        /* A break inside one source character has no corresponding byte boundary. */
        if (previous < 0 || end_byte <= previous ||
            end_byte <= state->token_start_byte || end_byte > state->text_len) {
            ubrk_close(state->iter);
            ereport(ERROR, (errmsg("ICU word boundary has no source byte offset")));
        }
    }

    *out_token = state->orig_text + state->token_start_byte;
    *out_token_len = end_byte - state->token_start_byte;
    state->token_start_byte = end_byte;
    PG_RETURN_INT32(convert_token_type(ubrk_getRuleStatus(state->iter)));
}

Datum
icuparser_end(PG_FUNCTION_ARGS)
{
    ParserState* state = (ParserState*)PG_GETARG_POINTER(0);

    ubrk_close(state->iter);

    if (state->utf16 != NULL) {
        pfree(state->utf16);
        pfree(state->byte_offsets);
    }
    pfree(state);

    PG_RETURN_VOID();
}

Datum
icuparser_headline(PG_FUNCTION_ARGS)
{
    // Placeholder to make it easier to implement in the future
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("icu_parser does not support headline creation")));
}
