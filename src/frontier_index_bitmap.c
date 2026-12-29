/* Merge the B-tree search arrays for a whole partition before draining
 * its heap. A block containing matches from several arrays is visited once.
 * PostgreSQL can make the bitmap lossy under work_mem pressure. Validate
 * every visible row against the full sorted frontier before scattering. */
#include "frontier_index_internal.h"
#include "nodes/tidbitmap.h"

static inline const lp_id *bitmap_id(const PresenceKey *keys, const PgTierScatter *tiers, size_t i)
{
    return tiers ? tiers->ids + i : &keys[i].id;
}

void lp_pg_fi_batch_bitmap(Relation table, Relation index, Snapshot snap, Oid native_id,
                           AttrNumber attr, PresenceKey *keys, size_t count, PgTierScatter *tiers,
                           TupleConversionMap *conversion, TupleTableSlot *projected,
                           TupleTableSlot *slot, NativeKeyVisit visit, void *context, const bool *done,
                           const ScanKeyData *second)
{
    TIDBitmap *pages = tbm_create((size_t)work_mem * 1024, NULL);
    int nkeys = second ? 2 : 1;
    IndexScanDesc scan = index_beginscan_bitmap(index, snap, NULL, nkeys);
    Oid equality = get_opfamily_member(index->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
    size_t width = Min(count, lp_pg_fi_array_ids());
    Datum *values = palloc_array(Datum, width);
    size_t arrays = 0;
    for (size_t i = 0; i < count;) {
        CHECK_FOR_INTERRUPTS();
        lp_pg_fi_read_ahead(index, tiers ? NULL : keys + i, tiers ? tiers->ids + i : NULL, Min(width, count-i));
        int n = 0;
        while (i < count && (size_t)n < width) {
            const lp_id *id = bitmap_id(keys, tiers, i++);
            values[n++] = PointerGetDatum(id);
            while (i < count && lp_id_eq(id, bitmap_id(keys, tiers, i))) i++;
        }
        ArrayType *wanted = construct_array(values, n, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
        ScanKeyData key[2];
        if (second) key[1] = *second;
        ScanKeyEntryInitialize(key, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                               index->rd_indcollation[0], get_opcode(equality), PointerGetDatum(wanted));
        index_rescan(scan, key, nkeys, NULL, 0);
        index_getbitmap(scan, pages);
        pfree(wanted);
        arrays++;
    }
    pfree(values);
    index_endscan(scan);

    uint64 lossy = 0, exact = 0, hits = 0;
    if (!tbm_is_empty(pages)) {
        TableScanDesc heap = table_beginscan_bm(table, snap, 0, NULL);
        heap->st.rs_tbmiterator = tbm_begin_iterate(pages, NULL, InvalidDsaPointer);
        bool recheck;
        while ((!done || !*done) && table_scan_bitmap_next_tuple(heap, slot, &recheck, &lossy, &exact)) {
            CHECK_FOR_INTERRUPTS();
            bool missing;
            if (tiers && AttributeNumberIsValid(tiers->tier)) {
                int16 tier = DatumGetInt16(slot_getattr(slot, tiers->tier, &missing));
                if (missing || tier < tiers->lower || tier > tiers->upper) {
                    ExecClearTuple(slot);
                    continue;
                }
            }
            Datum found = slot_getattr(slot, attr, &missing);
            if (missing) ereport(ERROR, (errmsg("Native bitmap reader: null primary ID")));
            const lp_id *id = (const lp_id *)DatumGetPointer(found);
            size_t lo = 0, hi = count;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (memcmp(bitmap_id(keys, tiers, mid)->b, id->b, sizeof(lp_id)) < 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo < count && lp_id_eq(bitmap_id(keys, tiers, lo), id)) {
                UniqueSpan span;
                if (tiers) {
                    size_t pos = tiers->positions[lo];
                    tiers->matched[pos] = true;
                    span = tiers->spans[pos];
                } else {
                    span = (UniqueSpan){lo, lo + 1};
                    while (span.end < count && lp_id_eq(&keys[span.end].id, id)) span.end++;
                }
                TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
                for (size_t k = span.begin; k < span.end && (!done || !*done); k++) visit(row, keys + k, context);
                if (projected) ExecClearTuple(projected);
                hits++;
            }
            ExecClearTuple(slot);
        }
        tbm_end_iterate(&heap->st.rs_tbmiterator);
        table_endscan(heap);
    }
    tbm_free(pages);
    elog(DEBUG1, "Laplace %s bitmap keys=%zu arrays=%zu hits=" UINT64_FORMAT
         " exact_pages=" UINT64_FORMAT " lossy_pages=" UINT64_FORMAT,
         RelationGetRelationName(table), count, arrays, hits, exact, lossy);
}
