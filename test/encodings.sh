#!/bin/sh
set -eu

check_tokens() (
    encoding=$1
    bytes=$2
    expected=$3
    database="pg_icu_parser_${encoding}_$$"
    createdb --template=template0 --locale=C --encoding="$encoding" "$database"
    trap 'dropdb "$database"' 0

    actual=$(psql -XAtq -d "$database" -v ON_ERROR_STOP=1 -v bytes="$bytes" <<'SQL'
CREATE EXTENSION pg_icu_parser;
WITH db(enc) AS (SELECT current_setting('server_encoding')::name)
SELECT string_agg(format('%s/%s/%s', tokid, octet_length(token),
                         encode(convert_to(token, enc), 'hex')), ' ' ORDER BY ordinality)
FROM db, ts_parse('icu_parser', convert_from(decode(:'bytes', 'hex'), enc)) WITH ORDINALITY;
SQL
    )
    if [ "$actual" != "$expected" ]; then
        printf '%s expected [%s], got [%s]\n' "$encoding" "$expected" "$actual" >&2
        exit 1
    fi
    printf '%s %s\n' "$encoding" "$actual"
)

# A supplementary character followed by another token, and a decomposed accent.
check_tokens UTF8 41f09f9880422065cc81 '1/1/41 3/4/f09f9880 1/1/42 3/1/20 1/3/65cc81'
check_tokens LATIN1 636166e92064e96ae021 '1/4/636166e9 3/1/20 1/4/64e96ae0 3/1/21'
# ICU decodes 8ff3ab to U+2160 but would encode it back as adb5.
check_tokens EUC_JP 8ff3ab21 '1/3/8ff3ab 3/1/21'
