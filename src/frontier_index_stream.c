/* Read ahead the B-tree pages for a batch of exact content IDs. This is
 * only an I/O hint. The ordinary index AM still performs every search,
 * high-key check, MVCC check and predicate lock. A concurrent page split,
 * deletion or duplicate first attribute may make a hint incomplete. */
#include "frontier_index_internal.h"
#include "storage/read_stream.h"

typedef struct {
    BlockNumber block;
    size_t begin, end;
} KeyRange;

typedef struct {
    KeyRange *items;
    size_t next, count;
} KeyLevel;

static BlockNumber level_block(ReadStream *stream, void *state, void *data)
{
    KeyLevel *level = state;
    return level->next == level->count ? InvalidBlockNumber : level->items[level->next++].block;
}

/* Find the last separator strictly smaller than the search key, with
 * the page's minus-infinity tuple as the first downlink. The first
 * attribute on these indexes is an ascending fixed-width blake3. */
static BlockNumber descend(Relation index, Page page, const lp_id *id)
{
    BTPageOpaque opaque = BTPageGetOpaque(page);
    OffsetNumber low = P_FIRSTDATAKEY(opaque), high = PageGetMaxOffsetNumber(page);
    if (low > high) return P_NONE;
    while (low < high) {
        OffsetNumber mid = low + (high - low + 1) / 2;
        ItemId item = PageGetItemId(page, mid);
        if (!ItemIdIsNormal(item)) return P_NONE;
        IndexTuple tuple = (IndexTuple)PageGetItem(page, item);
        if (BTreeTupleGetNAtts(tuple, index) < 1) return P_NONE;
        bool missing;
        Datum pivot = index_getattr(tuple, 1, RelationGetDescr(index), &missing);
        if (!missing && memcmp(DatumGetPointer(pivot), id->b, sizeof(lp_id)) < 0)
            low = mid;
        else high = mid - 1;
    }
    ItemId item = PageGetItemId(page, low);
    if (!ItemIdIsNormal(item)) return P_NONE;
    IndexTuple tuple = (IndexTuple)PageGetItem(page, item);
    return BTreeTupleGetDownLink(tuple);
}

void lp_pg_fi_read_ahead(Relation index, const PresenceKey *keys, const lp_id *ids, size_t count)
{
    if (count < 2 || index->rd_rel->relam != BTREE_AM_OID ||
        TupleDescAttr(RelationGetDescr(index), 0)->attlen != sizeof(lp_id) ||
        (index->rd_indoption[0] & INDOPTION_DESC)) return;
    Buffer meta = ReadBuffer(index, BTREE_METAPAGE);
    LockBuffer(meta, BUFFER_LOCK_SHARE);
    BTMetaPageData *bt = BTPageGetMeta(BufferGetPage(meta));
    BlockNumber root = bt->btm_fastroot;
    uint32 depth = bt->btm_fastlevel;
    UnlockReleaseBuffer(meta);
    if (root == P_NONE || !depth) return;

    KeyLevel level = {.items=palloc_array(KeyRange, count), .count=1};
    KeyRange *children = palloc_array(KeyRange, count);
    level.items[0] = (KeyRange){root, 0, count};
    size_t pages = 0, leaves = 0;
    for (;;) {
        size_t n = 0;
        ReadStream *reads = read_stream_begin_relation(READ_STREAM_FULL | READ_STREAM_USE_BATCHING,
            NULL, index, MAIN_FORKNUM, level_block, &level, 0);
        for (size_t i = 0; i < level.count; i++) {
            CHECK_FOR_INTERRUPTS();
            Buffer buf = read_stream_next_buffer(reads, NULL);
            if (!BufferIsValid(buf)) elog(ERROR, "short B-tree read stream");
            pages++;
            if (!depth) {
                leaves++;
                ReleaseBuffer(buf);
                continue;
            }
            const KeyRange *range = level.items + i;
            LockBuffer(buf, BUFFER_LOCK_SHARE);
            Page page = BufferGetPage(buf);
            BTPageOpaque opaque = BTPageGetOpaque(page);
            if (!PageIsNew(page) && !P_IGNORE(opaque) && !P_ISLEAF(opaque) && opaque->btpo_level == depth) {
                for (size_t j = range->begin; j < range->end; j++) {
                    BlockNumber child = descend(index, page, ids ? ids + j : &keys[j].id);
                    if (child == P_NONE) continue;
                    if (n && children[n-1].block == child && children[n-1].end == j)
                        children[n-1].end++;
                    else children[n++] = (KeyRange){child, j, j+1};
                }
            }
            UnlockReleaseBuffer(buf);
        }
        read_stream_end(reads);
        if (!n || !depth) break;
        KeyRange *old = level.items;
        level = (KeyLevel){.items=children, .count=n};
        children = old;
        depth--;
    }
    elog(DEBUG1, "Laplace B-tree read stream %s keys=%zu pages=%zu leaves=%zu",
         RelationGetRelationName(index), count, pages, leaves);
    pfree(children);
    pfree(level.items);
}
