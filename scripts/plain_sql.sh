#!/bin/sh
# Takes what formats the result for the DuckDB shell out of a query that `umbrette sql` has printed.
exec sed -e "s/printf('%\.6f', /(/g" -e 's/::VARCHAR//g' -e 's/coalesce(/(/g' -e "s/, 'NULL')/)/g"
