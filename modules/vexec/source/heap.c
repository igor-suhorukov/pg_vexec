/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * heap.c
 *	  Heap's page reader: a heap table's visible tuples deformed straight
 *	  into a batch's columns, a page at a time (pg_vector_executor.md
 *	  §3.5.2, V4).
 *
 * vexec begins the scan through table_beginscan() or
 * table_beginscan_parallel(), so heap keeps the snapshot's registration,
 * the predicate lock, the buffer strategy, synchronized scans and a
 * parallel scan's share of the blocks.  heap_beginscan() gives a sequential
 * scan its read stream (READ_STREAM_SEQUENTIAL | READ_STREAM_USE_BATCHING),
 * whose callback picks the blocks, serially or by the parallel scan's
 * chunks (PG19:src/backend/access/heap/heapam.c:255-315, 1168-1330).  The
 * reader takes each page from that stream as heap_fetch_next_buffer() does
 * (heapam.c:711-748), and has it prepared as heapgettup_pagemode() has it
 * (heapam.c:1074-1160): heap_prepare_pagescan() prunes it, takes the share
 * lock, runs PostgreSQL 19's batch MVCC test (HeapTupleSatisfiesMVCCBatch)
 * and the SERIALIZABLE check, and leaves the visible tuples' offsets in
 * rs_vistuples[] (heapam.c:619-703).  PostgreSQL's own TABLESAMPLE path
 * sets rs_cbuf and calls heap_prepare_pagescan() the same way
 * (PG19:src/backend/access/heap/heapam_handler.c:2215-2220).  So
 * visibility is never decided here: the distributed snapshot the port
 * builds into the executor's snapshot (pg19/modules/gp_core/gp_dtx.c:46-60)
 * reaches heap's own test.
 *
 * Then, for each visible tuple, the columns the scan reads are deformed
 * into the batch, as heap_deform_tuple() deforms a tuple
 * (PG19:src/backend/access/common/heaptuple.c:1254-1366): the attributes
 * before the first that has no fixed offset read at their attcacheoff, the
 * rest walked as align_fetch_then_add() walks them (access/tupmacs.h) --
 * a run of fixed-length attributes no column reads passed in one step
 * where no NULL comes before the columns (build_walk()) --
 * NULLs from the tuple's bitmap, and the attributes a tuple lacks -- added
 * by ALTER TABLE after it was written -- from their missing values
 * (getmissingattr()).  A value is written into its column's build shape
 * (batch.h) without passing through a Datum and a slot:
 *
 *	fixed-width, bool	its bytes, at the column's stride: the tuple holds
 *						them as a slot's Datum would;
 *	bounded numeric		a scaled int64 directly where the layout allows it;
 *	other varlena		for the types whose functions take a short header
 *						as it is, a Datum pointing into the page, which the
 *						batch keeps pinned (below); for the others, and past
 *						the pins, a copy in the batch's arena with the
 *						header those functions want (rows.c).
 *
 * The pins (§3.5.2, "late copying").  A page whose values a batch points
 * into stays pinned until the batch's consumer is done with it -- the next
 * batch, a rescan or the end -- the lifetime a batch's arena has, which is
 * what a consumer that keeps a value copies it for (§3.4.5).  How many
 * pages a batch may keep pinned depends on how heap reads the table (X2,
 * §3.18):
 *
 *	through a ring	a table larger than a quarter of shared_buffers is read
 *					through BAS_BULKREAD's ring of buffers, and PostgreSQL
 *					lets the read stream pin the whole ring for its look-ahead
 *					(PG19:src/backend/storage/buffer/freelist.c:442-500,
 *					581-588).  A pin more and the ring's next buffer is
 *					pinned, so heap takes a cold buffer from the whole pool
 *					instead, by the clock sweep: a batch of hits pinning its
 *					180 pages took 2.4 times the cycles.  So a batch pins at
 *					most VEXEC_HEAP_PINS pages past the current one, and
 *					copies the values of the pages past them;
 *	otherwise		a quarter of what the buffer manager lets the backend pin
 *					beyond what it holds (GetAdditionalPinLimit()), the rest
 *					left to the read streams and to the query's other scans,
 *					at least VEXEC_HEAP_PINS and at most a batch's rows, and
 *					past them the values are copied.
 *
 * A batch never ends early where its pins run out, as Velox ends one at a
 * size in bytes (velox/core/QueryConfig.h:494-518): a batch of a few
 * hundred rows costs its consumers more a row, an Arrow client its record
 * batches, and moves the batch edges the semantics corpus places its NULLs
 * at.
 *
 * A copy is not always the dearer: a kernel that reads every value whole,
 * LIKE's search, reads them faster from the batch's arena, where they lie
 * end to end, than from a batch's hundred pages; pointing wins where the
 * quals drop most rows, whose values a copy would have written for
 * nothing.  External TOAST pointers are pointed to, or copied, as pointers,
 * never fetched (§3.5.2).
 *
 * A scan that reads no column -- count(*) -- deforms nothing: a page's
 * rows are rs_ntuples, which heap_prepare_pagescan() counted (H1, §3.14).
 *
 * The quals checked before deforming (X3, §3.18; prefilter.c).  Where the
 * scan gives the reader checks, a tuple is walked as deform() walks it only
 * as far as the checks' attributes, each check made as the walk reaches its
 * attribute, the offsets of the attributes passed kept; the first that
 * fails drops the tuple, before anything of it is written into the batch,
 * and a tuple that passes is deformed from those offsets and on from where
 * the walk stopped.  The rows a check drops are counted, for the scan's
 * EXPLAIN ANALYZE and the table's statistics.
 *
 * A VecSort's running bound (H6, §3.14; vecsort.c), where the scan checks
 * it before its quals: a tuple whose bound key is strictly past the bound
 * is passed over before anything of it is deformed -- the key read as
 * heap_getattr() reads it, at its attcacheoff where it has one -- and never
 * enters the batch.
 *
 * Interrupts are checked once a page, and the rows a batch hands are
 * counted in the table's statistics once a batch, as heap_getnextslot()
 * counts each row it returns (pgstat_count_heap_getnext()).
 *
 * A bitmap heap scan's pages (H9, §3.14; VecBitmapHeapScan).  A scan
 * table_beginscan_bm() began, its iterator over a bitmap set, gives its
 * pages through heap's own preparation of a bitmap page,
 * BitmapHeapScanNextBlock() (PG19:src/backend/access/heap/
 * heapam_handler.c:2500): an exact page's offsets the bitmap holds, each
 * followed along its HOT chain to the version the snapshot sees, a lossy
 * page's every visible tuple, and the page's need of a recheck.  That
 * function is static; the access method's callback,
 * table_scan_bitmap_next_tuple(), returns a page's first tuple and leaves
 * the page prepared as page mode leaves one -- its visible tuples' offsets
 * in rs_vistuples[], their number in rs_ntuples -- so the reader takes the
 * first through it, and the rest of the page as it takes a sequential
 * scan's.  The rows are counted as fetched, as that callback counts them
 * (pgstat_count_heap_fetch()).
 *
 * It leans on heap's internals: HeapScanDescData's fields and the page-mode
 * protocol (access/heapam.h).  A release that changes them is checked here
 * (§7); the slot path stays for a scan the reader does not take: a
 * snapshot that is not MVCC's, where heap reads no page at a time.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"
#include "expr/intlike.h"

#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/relscan.h"
#include "access/tableam.h"
#include "access/tupmacs.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "storage/read_stream.h"
#include "utils/rel.h"
#include "varatt.h"

#include "vexec.h"
#include "batch/batch.h"
#include "exec/exec.h"
#include "expr/expr.h"
#include "expr/inset.h"
#include "source/source.h"

/* What a column's value is written as, per column. */
typedef enum HeapColKind
{
	HC_BOOL,					/* BYTE_BOOL */
	HC_FIXED,					/* FIXED: its bytes at the stride */
	HC_VARLENA_PAGE,			/* DATUM, pointing into the page where it may */
	HC_COPY						/* DATUM, copied into the arena */
} HeapColKind;

/*
 * A step of the walk past the attributes no column reads (deform()): one
 * attribute -- one read, or one of varying length -- or a run of
 * fixed-length attributes none reads, passed at once.
 */
typedef struct HeapWalkStep
{
	int16		attnum;			/* its first attribute, from 0 */
	int16		col;			/* the column it is read into, or -1 */
	int16		natts;			/* a run's attributes; 0: one attribute */
	uint32		end[8];			/* a run: the offset past it, for a start
								 * of residue r mod 8 less r, plus r */
} HeapWalkStep;

struct VexecHeapReader
{
	HeapScanDesc scan;
	bool		bitmap;			/* a bitmap heap scan's pages */
	TupleTableSlot *slot;		/* bitmap: the callback's, for a page's first
								 * tuple */
	uint64		exact_pages;	/* bitmap: as the callback counts them */
	uint64		lossy_pages;
	Relation	rel;
	TupleDesc	desc;
	int			ncols;			/* attributes read, attnos ascending */
	const AttrNumber *attrs;
	uint8	   *kinds;			/* HeapColKind, per attribute read */
	int			maxattr;		/* the highest attno read */
	bool		need_tid;		/* the batch's last column is ctid */
	bool		any_page_values;	/* some column may point into pages */

	/*
	 * The walk from the first attribute without a fixed offset to the last
	 * read, for a tuple with no NULL before it that holds it (deform())
	 */
	int			walk_start;
	HeapWalkStep *walk;
	int			nwalk;
	int			packed_steps;	/* leading varlenas in the projection walk */
	int			cwalk_start;	/* the same with X3's checks' attributes, */
	HeapWalkStep *cwalk;		/* stepped on too, up to the deepest read */
	int			ncwalk;			/* or checked */
	int			var_prefix;		/* consecutive varlenas through the first check */

	bool		on_page;		/* rs_cbuf holds a prepared page */
	uint32		index;			/* its next tuple, into rs_vistuples[] */
	bool		page_values;	/* the batch being filled points into it */
	bool		done;

	Buffer	   *pins;			/* pages the current batch points into, past
								 * the current one */
	int			npins;
	int			maxpins;		/* the batch's share of the pins (above) */
	int64		copied_pages;	/* pages whose values were copied */

	VexecSortBound *bound;		/* a VecSort's running bound, or NULL */
	int			bound_checks;	/* since its context was last reset */

	/* X3: the quals checked before a tuple is deformed (above) */
	VexecHeapCheck *checks;
	int			nchecks;
	bool		mod_checks;		/* some checks need selectivity feedback */
	bool		checks_now;		/* at least one check is active this batch */
	int			check_maxattr;	/* the deepest attribute a check reads */
	int32	   *offs;			/* per attribute, its offset the walk found,
								 * -1 for a NULL */
	int64		prefiltered;	/* rows the checks dropped */

	/*
	 * X6: a VecHashJoin's inner keys, checked first (exec.h), where the walk
	 * goes by steps; the batch's counts for its switch
	 */
	struct VexecJoinFilter *jf;
	VexecJoinFilter *extra_join_filters;
	int			jf_att;			/* from 0 */
	int16		jf_typlen;
	bool		jf_now;			/* checked in the batch being read */
	int			jf_checked;
	int			jf_passed;

	int64		pages;			/* for EXPLAIN ANALYZE */
};

/*
 * The pins a batch may hold past the scan's current page (above): through a
 * ring, VEXEC_HEAP_PINS; otherwise a quarter of what the backend may pin
 * beyond what it holds, at least VEXEC_HEAP_PINS, at most a batch's rows,
 * which can lie on as many pages.
 */
static void
pin_budget(VexecHeapReader *hr)
{
	uint32		share = GetAdditionalPinLimit() / 4;

	if (hr->scan->rs_strategy != NULL)
		hr->maxpins = VEXEC_HEAP_PINS;
	else
		hr->maxpins = (int) Min(Max(share, (uint32) VEXEC_HEAP_PINS), (uint32) vexec_batch_rows);
	hr->pins = palloc(sizeof(Buffer) * hr->maxpins);
}

/*
 * Whether the page reader can read a relation: heap's, under a snapshot
 * heap reads a page at a time.
 */
bool
vexec_heap_reader_possible(Relation rel)
{
	return rel->rd_tableam == GetHeapamTableAmRoutine();
}

/*
 * The reader of a scan table_beginscan() or table_beginscan_parallel()
 * began on a heap table, for the attributes attrs (ascending, none
 * dropped) and ctid where need_tid: the batch's columns are those, in that
 * order.  NULL where heap does not read the scan a page at a time: its
 * snapshot is not MVCC's, or it has no read stream.
 */
static void set_kinds(VexecHeapReader *hr, VexecBatch *batch);
static void build_walk(VexecHeapReader *hr);
static void checked_walk(VexecHeapReader *hr);

VexecHeapReader *
vexec_heap_reader_begin(TableScanDesc sscan, VexecBatch *batch, int nattrs,
						const AttrNumber *attrs, bool need_tid)
{
	HeapScanDesc scan = (HeapScanDesc) sscan;
	VexecHeapReader *hr;

	if (!vexec_heap_reader_possible(sscan->rs_rd) ||
		(sscan->rs_flags & SO_ALLOW_PAGEMODE) == 0 ||
		(sscan->rs_flags & SO_TYPE_SEQSCAN) == 0 ||
		scan->rs_read_stream == NULL || sscan->rs_nkeys != 0)
		return NULL;

	hr = palloc0(sizeof(VexecHeapReader));
	hr->scan = scan;
	hr->rel = sscan->rs_rd;
	hr->desc = RelationGetDescr(hr->rel);
	hr->ncols = nattrs;
	hr->attrs = attrs;
	hr->need_tid = need_tid;
	hr->kinds = palloc(Max(nattrs, 1));
	hr->maxattr = nattrs > 0 ? attrs[nattrs - 1] : 0;
	pin_budget(hr);
	set_kinds(hr, batch);
	build_walk(hr);
	return hr;
}

/* How each column of the batch is written (HeapColKind). */
static void
set_kinds(VexecHeapReader *hr, VexecBatch *batch)
{
	int			i;

	for (i = 0; i < hr->ncols; i++)
	{
		const VexecType *type = batch->types[i];

		switch (type->tclass)
		{
			case VEXEC_TC_BOOL:
				hr->kinds[i] = HC_BOOL;
				break;
			case VEXEC_TC_FIXED:
			case VEXEC_TC_DATE:
			case VEXEC_TC_TIMESTAMP:
			case VEXEC_TC_INTERVAL:
			case VEXEC_TC_BYREF:
				hr->kinds[i] = HC_FIXED;
				break;
			case VEXEC_TC_VARLENA:

				/*
				 * The types whose functions read a short header as it is
				 * point into the page; the others would copy a short header
				 * on every call, so they get one copy, with the header they
				 * take (§3.4.2).
				 */
				if (type->short_ok && type->typlen == -1)
				{
					hr->kinds[i] = HC_VARLENA_PAGE;
					hr->any_page_values = true;
				}
				else
					hr->kinds[i] = HC_COPY;
				break;
			default:			/* numeric, cstring */
				hr->kinds[i] = HC_COPY;
				break;
		}
	}
}

/*
 * The reader of a bitmap heap scan table_beginscan_bm() began on a heap
 * table, whose iterator over its bitmap is set (above).  slot is a slot of
 * the table's for the callback, which the reader clears.
 */
VexecHeapReader *
vexec_heap_reader_begin_bitmap(TableScanDesc sscan, VexecBatch *batch, int nattrs,
							   const AttrNumber *attrs, bool need_tid, TupleTableSlot *slot)
{
	HeapScanDesc scan = (HeapScanDesc) sscan;
	VexecHeapReader *hr;

	/* heap prepares a bitmap page as page mode prepares one */
	if (!vexec_heap_reader_possible(sscan->rs_rd) ||
		(sscan->rs_flags & SO_TYPE_BITMAPSCAN) == 0 || sscan->rs_nkeys != 0)
		return NULL;
	hr = palloc0(sizeof(VexecHeapReader));
	hr->scan = scan;
	hr->rel = sscan->rs_rd;
	hr->desc = RelationGetDescr(hr->rel);
	hr->ncols = nattrs;
	hr->attrs = attrs;
	hr->need_tid = need_tid;
	hr->kinds = palloc(Max(nattrs, 1));
	hr->maxattr = nattrs > 0 ? attrs[nattrs - 1] : 0;
	hr->bitmap = true;
	hr->slot = slot;
	pin_budget(hr);
	set_kinds(hr, batch);
	build_walk(hr);
	return hr;
}

/* Let go of the pages the last batch pointed into. */
static void
release_pins(VexecHeapReader *hr)
{
	int			i;

	for (i = 0; i < hr->npins; i++)
		ReleaseBuffer(hr->pins[i]);
	hr->npins = 0;
}

/*
 * The scan's next page, prepared: as heap_fetch_next_buffer() and
 * heapgettup_pagemode() take it, forward.  The page before it is let go,
 * or its pin kept for the batch that points into it.  False at the end.
 */
static bool
next_bitmap_page(VexecHeapReader *hr);

static bool
next_page(VexecHeapReader *hr)
{
	HeapScanDesc scan = hr->scan;

	if (hr->bitmap)
		return next_bitmap_page(hr);
	if (BufferIsValid(scan->rs_cbuf))
	{
		if (hr->page_values)
		{
			Assert(hr->npins < hr->maxpins);
			hr->pins[hr->npins++] = scan->rs_cbuf;
		}
		else
			ReleaseBuffer(scan->rs_cbuf);
		scan->rs_cbuf = InvalidBuffer;
	}
	hr->page_values = false;
	hr->on_page = false;

	/* once a page, as heap_fetch_next_buffer() checks */
	CHECK_FOR_INTERRUPTS();

	Assert(ScanDirectionIsForward(scan->rs_dir));
	scan->rs_cbuf = read_stream_next_buffer(scan->rs_read_stream, NULL);
	if (!BufferIsValid(scan->rs_cbuf))
	{
		/* the end of the scan, as heapgettup_pagemode() leaves it */
		scan->rs_cblock = InvalidBlockNumber;
		scan->rs_prefetch_block = InvalidBlockNumber;
		scan->rs_ctup.t_data = NULL;
		scan->rs_inited = false;
		return false;
	}
	scan->rs_cblock = BufferGetBlockNumber(scan->rs_cbuf);
	heap_prepare_pagescan(&scan->rs_base);
	hr->on_page = true;
	hr->index = 0;
	hr->pages++;
	return true;
}

/*
 * A bitmap heap scan's next page, prepared by heap: the callback returns its
 * first tuple, which the slot lets go of, and leaves its visible tuples'
 * offsets in rs_vistuples[].  The page before is let go by heap as it moves
 * on, so where the batch points into it the reader pins it once more, for
 * the batch.  False at the end of the bitmap.
 */
static bool
next_bitmap_page(VexecHeapReader *hr)
{
	HeapScanDesc scan = hr->scan;
	bool		recheck;

	if (BufferIsValid(scan->rs_cbuf) && hr->page_values)
	{
		Assert(hr->npins < hr->maxpins);
		IncrBufferRefCount(scan->rs_cbuf);
		hr->pins[hr->npins++] = scan->rs_cbuf;
	}
	hr->page_values = false;
	hr->on_page = false;

	CHECK_FOR_INTERRUPTS();

	/* past the page's last tuple, so that the callback moves to the next page */
	scan->rs_cindex = scan->rs_ntuples;
	if (!table_scan_bitmap_next_tuple(&scan->rs_base, hr->slot, &recheck,
									  &hr->lossy_pages, &hr->exact_pages))
	{
		ExecClearTuple(hr->slot);
		return false;
	}
	ExecClearTuple(hr->slot);
	Assert(scan->rs_cindex == 1 && scan->rs_ntuples >= 1);
	hr->index = 0;
	hr->on_page = true;
	hr->pages++;

	/* the callback counted the first as fetched; the rest are counted here */
	if (scan->rs_ntuples > 1 && pgstat_should_count_relation(hr->rel))
		hr->rel->pgstat_info->counts.tuples_fetched += scan->rs_ntuples - 1;
	return true;
}

/*
 * The walk past the attributes no column reads (X3, §3.18), from the first
 * attribute without a fixed offset to the last read: a step an attribute
 * read or of varying length, and a step for each run of fixed-length
 * attributes none reads.  Where a run ends depends on where it starts only
 * by the start's residue mod 8, as no alignment exceeds 8 -- each
 * attribute of it lies at its start aligned, which shifts with the start
 * by any multiple of 8 -- so the run's end is tabled for the eight
 * residues, and a tuple passes it in one step where heap_deform_tuple()
 * takes an attribute at a time.  A table of hits' 105 columns read up to
 * its 41st walks 15 steps for 41 attributes.
 */
static HeapWalkStep *
walk_steps(VexecHeapReader *hr, int start, int end, const bool *checked, int *nsteps)
{
	TupleDesc	desc = hr->desc;
	HeapWalkStep *steps = palloc(sizeof(HeapWalkStep) * Max(end - start, 1));
	int			n = 0;
	int			c = 0;
	int			attnum;

	while (c < hr->ncols && hr->attrs[c] <= start)
		c++;
	for (attnum = start; attnum < end;)
	{
		HeapWalkStep *st = &steps[n++];
		CompactAttribute *a = TupleDescCompactAttr(desc, attnum);
		bool		read = c < hr->ncols && hr->attrs[c] == attnum + 1;

		st->attnum = (int16) attnum;
		st->col = -1;
		st->natts = 0;
		if (!read && !(checked && checked[attnum]) && a->attlen > 0)
		{
			int			last = attnum;

			while (last < end &&
				   TupleDescCompactAttr(desc, last)->attlen > 0 &&
				   !(c < hr->ncols && hr->attrs[c] == last + 1) &&
				   !(checked && checked[last]))
				last++;
			st->natts = (int16) (last - attnum);
			for (int r = 0; r < 8; r++)
			{
				uint32		off = (uint32) r;

				for (int i = attnum; i < last; i++)
				{
					CompactAttribute *b = TupleDescCompactAttr(desc, i);

					off = TYPEALIGN(b->attalignby, off) + b->attlen;
				}
				st->end[r] = off;
			}
			attnum = last;
			continue;
		}
		if (read)
			st->col = (int16) c++;
		attnum++;
	}
	*nsteps = n;
	return steps;
}

static void
build_walk(VexecHeapReader *hr)
{
	hr->walk_start = Min(hr->desc->firstNonCachedOffsetAttr, hr->maxattr);
	hr->walk = walk_steps(hr, hr->walk_start, hr->maxattr, NULL, &hr->nwalk);
	while (hr->packed_steps < hr->nwalk &&
		   TupleDescCompactAttr(hr->desc, hr->walk_start + hr->packed_steps)->attlen == -1)
		hr->packed_steps++;
}

/* A walk step: past it, and, one attribute's, its offset kept. */
static inline uint32
walk_step(const VexecHeapReader *hr, const HeapWalkStep *st, const char *tp, uint32 off,
		  uint32 *at)
{
	CompactAttribute *cattr;

	if (st->natts > 0)
		return (off & ~(uint32) 7) + st->end[off & 7];
	cattr = TupleDescCompactAttr(hr->desc, st->attnum);
	if (cattr->attlen != -1 || !VARATT_IS_SHORT(tp + off))
		off = TYPEALIGN(cattr->attalignby, off);
	*at = off;
	if (cattr->attlen > 0)
		return off + cattr->attlen;
	if (cattr->attlen == -1)
		return off + VARSIZE_ANY(tp + off);
	return off + strlen(tp + off) + 1;
}

/* Copy a fixed-length attribute without assuming source alignment. */
static inline void
copy_fixed(char *dst, const char *p, int len)
{
	/* Constant lengths compile to unaligned loads and stores. */
	switch (len)
	{
		case 2:
			memcpy(dst, p, 2);
			break;
		case 4:
			memcpy(dst, p, 4);
			break;
		case 8:
			memcpy(dst, p, 8);
			break;
		case 16:
			memcpy(dst, p, 16);
			break;
		default:
			memcpy(dst, p, len);
	}
}

/* A value the tuple holds at p, written into row `row` of column c. */
static inline void
store_value(VexecHeapReader *hr, VexecBatch *in, int c, int row, const char *p,
			bool page_values)
{
	VexecVec   *v = &in->cols[c];

	if (v->validity)
		vexec_bit_set(v->validity, row);
	switch (hr->kinds[c])
	{
		case HC_BOOL:
			((uint8 *) v->values)[row] = *(const uint8 *) p != 0;
			break;
		case HC_FIXED:
			{
				char	   *dst = (char *) v->values + (Size) row * v->shape.stride;

				copy_fixed(dst, p, v->type->typlen);
			}
			break;
		case HC_VARLENA_PAGE:
			if (page_values)
			{
				((Datum *) v->values)[row] = PointerGetDatum(p);
				break;
			}
			pg_fallthrough;
		case HC_COPY:
			if (v->shape.layout == VEXEC_SCALED)
				vexec_vec_write_scaled(in, v, row, PointerGetDatum(p));
			else
				((Datum *) v->values)[row] = vexec_varlena_copy(in, v->type, PointerGetDatum(p));
			break;
	}
}

/* A NULL in row `row` of column c. */
static inline void
store_null(VexecBatch *in, int c, int row)
{
	VexecVec   *v = &in->cols[c];

	vexec_vec_set_null(in, v, row);
	if (v->shape.layout == VEXEC_DATUM)
		((Datum *) v->values)[row] = (Datum) 0;
}

/* A value given as a Datum -- an attribute's missing value -- into row `row`. */
static void
store_datum(VexecBatch *in, int c, int row, Datum d, bool isnull)
{
	VexecVec   *v = &in->cols[c];
	const VexecType *type = v->type;

	if (isnull)
	{
		store_null(in, c, row);
		return;
	}
	if (v->validity)
		vexec_bit_set(v->validity, row);
	switch (v->shape.layout)
	{
		case VEXEC_SCALED:
			vexec_vec_write_scaled(in, v, row, d);
			break;
		case VEXEC_BYTE_BOOL:
			((uint8 *) v->values)[row] = DatumGetBool(d) ? 1 : 0;
			break;
		case VEXEC_FIXED:
			{
				char	   *p = (char *) v->values + (Size) row * v->shape.stride;

				if (type->typbyval)
					store_att_byval(p, d, type->typlen);
				else
					memcpy(p, DatumGetPointer(d), type->typlen);
				break;
			}
		default:
			((Datum *) v->values)[row] = vexec_varlena_copy(in, type, d);
			break;
	}
}

/*
 * The columns a tuple gives, into row `row`: as heap_deform_tuple() reads
 * them, but only those read, and each written into its column.
 */
static pg_always_inline void
deform(VexecHeapReader *hr, VexecBatch *in, int row, HeapTupleHeader tup,
	   bool page_values)
{
	TupleDesc	desc = hr->desc;
	bool		hasnulls = (tup->t_infomask & HEAP_HASNULL) != 0;
	const uint8 *bp = tup->t_bits;
	const char *tp = (const char *) tup + tup->t_hoff;
	int			natts = Min((int) HeapTupleHeaderGetNatts(tup), desc->natts);
	int			limit = Min(natts, hr->maxattr);
	int			cached = Min(desc->firstNonCachedOffsetAttr, limit);
	int			first_null = limit;
	int			c = 0;
	int			attnum;
	uint32		off = 0;

	if (hasnulls && limit > 0)
	{
		first_null = first_null_attr(bp, limit);
		cached = Min(cached, first_null);
	}

	/* the attributes at fixed offsets: read where they are */
	while (c < hr->ncols && hr->attrs[c] <= cached)
	{
		CompactAttribute *cattr = TupleDescCompactAttr(desc, hr->attrs[c] - 1);

		store_value(hr, in, c, row, tp + cattr->attcacheoff, page_values);
		c++;
	}

	/* the rest, walked from the first without a fixed offset */
	if (c < hr->ncols && hr->attrs[c] <= limit)
	{
		if (cached > 0)
		{
			CompactAttribute *last = TupleDescCompactAttr(desc, cached - 1);

			off = last->attcacheoff + last->attlen;
		}

		/*
		 * By the steps (build_walk()), where no NULL comes before the last
		 * attribute read and the tuple holds it
		 */
		if (limit == hr->maxattr && first_null >= limit)
		{
			int			i = 0;

			Assert(cached == hr->walk_start);
			/* As in the checked walk, a short datum needs no alignment
			 * or descriptor lookup. Resume at the first exceptional value. */
			for (; i < hr->packed_steps; i++)
			{
				const char *p = tp + off;
				int			col = hr->walk[i].col;

				if (!VARATT_IS_SHORT(p) || VARATT_IS_EXTERNAL(p))
					break;
				off += VARSIZE_SHORT(p);
				if (col >= 0)
					store_value(hr, in, col, row, p, page_values);
			}
			for (; i < hr->nwalk; i++)
			{
				const HeapWalkStep *st = &hr->walk[i];
				uint32		at = 0;

				off = walk_step(hr, st, tp, off, &at);
				if (st->col >= 0)
					store_value(hr, in, st->col, row, tp + at, page_values);
			}
			return;
		}
		for (attnum = cached; attnum < limit && c < hr->ncols; attnum++)
		{
			CompactAttribute *cattr = TupleDescCompactAttr(desc, attnum);
			bool		wanted = hr->attrs[c] == attnum + 1;

			if (attnum >= first_null && att_isnull(attnum, bp))
			{
				if (wanted)
				{
					store_null(in, c, row);
					c++;
				}
				continue;
			}

			/* align, as align_fetch_then_add() does */
			if (cattr->attlen != -1 || !VARATT_IS_SHORT(tp + off))
				off = TYPEALIGN(cattr->attalignby, off);
			if (wanted)
			{
				store_value(hr, in, c, row, tp + off, page_values);
				c++;
			}
			if (cattr->attlen > 0)
				off += cattr->attlen;
			else if (cattr->attlen == -1)
				off += VARSIZE_ANY(tp + off);
			else
				off += strlen(tp + off) + 1;
		}
	}

	/* the attributes the tuple lacks: their missing values */
	for (; c < hr->ncols; c++)
	{
		bool		isnull;
		Datum		d = getmissingattr(desc, hr->attrs[c], &isnull);

		store_datum(in, c, row, d, isnull);
	}
}

/*
 * X3: the scan's quals the reader checks on a tuple before deforming it,
 * by their attributes' depth (prefilter.c).
 */
void
vexec_heap_reader_set_checks(VexecHeapReader *hr, VexecHeapCheck *checks, int nchecks)
{
	hr->checks = checks;
	hr->nchecks = nchecks;
	hr->checks_now = nchecks > 0;
	hr->mod_checks = false;
	hr->check_maxattr = 0;
	for (int i = 0; i < nchecks; i++)
	{
		hr->check_maxattr = Max(hr->check_maxattr, checks[i].attnum);
		hr->mod_checks |= checks[i].kind == VEXEC_CHECK_INT_MOD;
	}
	if (hr->jf != NULL)
		hr->check_maxattr = Max(hr->check_maxattr, hr->jf_att + 1);
	checked_walk(hr);
}

/* Require at least three quarters of checked rows to be rejected before
 * keeping the scalar check enabled. Probe again after 32 batches so a
 * later selective region can enable it again;
 * the skipped batches take deform(), not a scalar no-op check per tuple. */
#define MODULO_CHECK_SAMPLE_ROWS 1024
#define MODULO_CHECK_OFF_BATCHES 32

static void
checks_for_batch(VexecHeapReader *hr)
{
	if (!hr->mod_checks)
		return;
	hr->checks_now = false;
	for (int i = 0; i < hr->nchecks; i++)
	{
		VexecHeapCheck *k = &hr->checks[i];

		if (k->kind == VEXEC_CHECK_INT_MOD)
		{
			if (k->mod_off_batches > 0)
				k->mod_off_batches--;
			else if (k->mod_checked >= MODULO_CHECK_SAMPLE_ROWS)
			{
				if (k->mod_passed > k->mod_checked / 4)
					k->mod_off_batches = MODULO_CHECK_OFF_BATCHES;
				k->mod_checked = k->mod_passed = 0;
			}
			if (k->mod_off_batches > 0)
				k->mod_skipped_batches++;
		}
		hr->checks_now |= k->mod_off_batches == 0;
	}
}

/* The walk by steps with the checks' attributes stepped on (build_walk()). */
static void
checked_walk(VexecHeapReader *hr)
{
	int			end = Max(hr->maxattr, hr->check_maxattr);
	bool	   *checked;

	if (hr->nchecks == 0 && hr->jf == NULL)
		return;
	if (hr->offs == NULL)
		hr->offs = palloc(sizeof(int32) * Max(hr->desc->natts, 1));
	checked = palloc0(sizeof(bool) * Max(end, 1));
	for (int i = 0; i < hr->nchecks; i++)
	{
		checked[hr->checks[i].attnum - 1] = true;
		if (hr->checks[i].other_attnum)
			checked[hr->checks[i].other_attnum - 1] = true;
	}
	if (hr->jf != NULL)
		checked[hr->jf_att] = true;
	hr->cwalk_start = Min(hr->desc->firstNonCachedOffsetAttr, end);
	if (hr->cwalk != NULL)
		pfree(hr->cwalk);
	hr->cwalk = walk_steps(hr, hr->cwalk_start, end, checked, &hr->ncwalk);
	/* Each varlena occupies exactly one step, even if it isn't projected. */
	hr->var_prefix = 0;
	if (hr->nchecks > 0)
	{
		int			a = hr->cwalk_start;

		while (a < hr->checks[0].attnum && TupleDescCompactAttr(hr->desc, a)->attlen == -1)
			a++;
		hr->var_prefix = a - hr->cwalk_start;
	}
	pfree(checked);
}

/*
 * X6: a VecHashJoin's inner keys, which the reader checks on a tuple first,
 * before its other checks and before anything of it is deformed, where its
 * walk goes by steps -- no NULL before the deepest attribute read or
 * checked; a row it passes is checked again among the batch's rows, where
 * the node checks the filter (node.c) -- and the attribute of the key, an
 * integer of 2, 4 or 8 bytes.
 */
void
vexec_heap_reader_set_join_filter(VexecHeapReader *hr, struct VexecJoinFilter *jf,
								  AttrNumber attno)
{
	hr->jf = jf;
	hr->jf_att = attno - 1;
	hr->jf_typlen = TupleDescCompactAttr(hr->desc, attno - 1)->attlen;
	hr->check_maxattr = Max(hr->check_maxattr, (int) attno);
	checked_walk(hr);
}

void
vexec_heap_reader_set_join_filters(VexecHeapReader *hr, VexecJoinFilter *filters)
{
	hr->extra_join_filters = filters;
}

/* Cap the simultaneous checks on a tuple. The joins keep every predicate. */
#define MAX_HEAP_JOIN_FILTERS	4

typedef struct HeapJoinFilter
{
	VexecJoinFilter *filter;
	int			offset;
	int16		typlen;
	int			checked;
	int			removed;
} HeapJoinFilter;

static int
heap_join_filters_for_batch(VexecHeapReader *hr, HeapJoinFilter *checks)
{
	int			n = 0;

	for (VexecJoinFilter *f = hr->extra_join_filters;
		 f != NULL && n < MAX_HEAP_JOIN_FILTERS; f = f->heap_next)
	{
		CompactAttribute *attr;

		if (!f->active || f->bits == NULL)
			continue;
		if (f->off > 0)
		{
			f->off--;
			f->off_batches++;
			continue;
		}
		attr = TupleDescCompactAttr(hr->desc, f->attno - 1);
		checks[n++] = (HeapJoinFilter) {.filter = f, .offset = attr->attcacheoff, .typlen = attr->attlen};
	}
	return n;
}

/* With NULLs or a short pre-ALTER tuple, let the join decide. */
static inline bool
heap_join_filters_pass(HeapJoinFilter *checks, int n, HeapTupleHeader tup)
{
	const char *data = (const char *) tup + tup->t_hoff;
	int			natts = HeapTupleHeaderGetNatts(tup);

	if (tup->t_infomask & HEAP_HASNULL)
		return true;
	for (int i = 0; i < n; i++)
	{
		HeapJoinFilter *check = &checks[i];
		VexecJoinFilter *f = check->filter;
		const char *p = data + check->offset;
		int64		key;

		if (f->attno > natts)
			continue;
		key = check->typlen == 4 ? *(const int32 *) p :
			check->typlen == 8 ? *(const int64 *) p : *(const int16 *) p;
		check->checked++;
		if (!vexec_join_filter_has(f, key))
		{
			check->removed++;
			return false;
		}
	}
	return true;
}

int64
vexec_heap_reader_prefiltered(VexecHeapReader *hr)
{
	return hr->prefiltered;
}

/* An integer-like attribute's value at p, by its length. */
static inline int64
check_int(const VexecHeapCheck *k, const char *p)
{
	switch (k->attlen)
	{
		case 1:
			return *(const uint8 *) p;
		case 2:
			{
				int16		v;

				memcpy(&v, p, sizeof(v));
				return v;
			}
		case 4:
			{
				int32		v;

				memcpy(&v, p, sizeof(v));
				return k->is_unsigned ? (int64) (uint32) v : (int64) v;
			}
		default:
			{
				int64		v;

				memcpy(&v, p, sizeof(v));
				return v;
			}
	}
}

/* Both dates are present when the walk reaches the later one. A NULL
 * operand fails any ordered comparison, including a pair of NULLs. */
static inline bool
dates_pass(const VexecHeapReader *hr, const VexecHeapCheck *k,
		   const char *tp, int cached, const char *p)
{
	int			a = k->other_attnum - 1;
	int			off = a < cached ? TupleDescCompactAttr(hr->desc, a)->attcacheoff : hr->offs[a];
	int32		x;
	int32		y;

	if (p == NULL || off < 0)
		return false;
	memcpy(&x, p, sizeof(x));
	memcpy(&y, tp + off, sizeof(y));
	switch (k->cmp)
	{
		case COMPARE_LT:
			return x < y;
		case COMPARE_LE:
			return x <= y;
		case COMPARE_GT:
			return x > y;
		case COMPARE_GE:
			return x >= y;
		default:
			pg_unreachable();
	}
}

static inline bool
matches_bytes(const VexecHeapCheck *k, const char *data, int len)
{
	for (int i = 0; i < k->nvalues; i++)
		if (len == k->lens[i] && memcmp(data, k->bytes[i], len) == 0)
			return true;
	return false;
}

/*
 * Whether a tuple's attribute, at p -- NULL for a NULL -- passes a check:
 * as the qual would answer, a NULL failing, except where the reader cannot
 * read the value as it lies, which passes.
 */
static bool
check_passes(VexecHeapCheck *k, const char *p)
{
	bool		m = false;

	if (k->kind == VEXEC_CHECK_INT_MOD)
	{
		int32		v;

		if (p != NULL)
		{
			memcpy(&v, p, sizeof(v));
			m = v % k->mod_divisor == k->mod_remainder;
		}
		k->mod_checked++;
		k->mod_total++;
		k->mod_passed += m;
		return m;
	}
	if (k->kind == VEXEC_CHECK_NULL)
		return (p == NULL) != k->negate;
	/* Even a NULL column must not suppress a pending InitPlan. */
	if (p == NULL)
		return k->kind == VEXEC_CHECK_PARAM_BYTES && k->param->execPlan != NULL;
	switch (k->kind)
	{
		case VEXEC_CHECK_INT_LIKE:
			return vexec_integer_like_matches(k->int_like, check_int(k, p));
		case VEXEC_CHECK_INT:
			{
				int64		v = check_int(k, p);

				switch (k->cmp)
				{
					case COMPARE_EQ:
						for (int i = 0; i < k->nvalues && !m; i++)
							m = v == k->ints[i];
						break;
					case COMPARE_LT:
						m = v < k->ints[0];
						break;
					case COMPARE_LE:
						m = v <= k->ints[0];
						break;
					case COMPARE_GT:
						m = v > k->ints[0];
						break;
					case COMPARE_GE:
						m = v >= k->ints[0];
						break;
				}
				break;
			}
		case VEXEC_CHECK_INT_SET:
			m = vexec_inset_has_int(k->set, check_int(k, p));
			break;
		case VEXEC_CHECK_PARAM_BYTES:
			{
				const char *other;
				Size		len;

				if (k->param->execPlan != NULL)
					return true;
				if (k->param->isnull)
					return false;
				other = DatumGetPointer(k->param->value);
				if (VARATT_IS_COMPRESSED(p) || VARATT_IS_EXTERNAL(p) ||
					VARATT_IS_COMPRESSED(other) || VARATT_IS_EXTERNAL(other))
					return true;
				len = VARSIZE_ANY_EXHDR(p);
				return len == VARSIZE_ANY_EXHDR(other) &&
					memcmp(VARDATA_ANY(p), VARDATA_ANY(other), len) == 0;
			}
		case VEXEC_CHECK_BYTES_SET:
			if (VARATT_IS_COMPRESSED(p) || VARATT_IS_EXTERNAL(p))
				return true;	/* the node decides it */
			m = vexec_inset_has_bytes(k->set, VARDATA_ANY(p), VARSIZE_ANY_EXHDR(p));
			break;
		case VEXEC_CHECK_BYTES:
		case VEXEC_CHECK_LIKE:
			{
				const char *a;
				int			alen;

				if (VARATT_IS_COMPRESSED(p) || VARATT_IS_EXTERNAL(p))
					return true;	/* the node decides it */
				a = VARDATA_ANY(p);
				alen = VARSIZE_ANY_EXHDR(p);
				if (k->kind == VEXEC_CHECK_BYTES)
				{
					m = matches_bytes(k, a, alen);
					break;
				}
				switch (k->like_kind)
				{
					case VEXEC_LIKE_EXACT:
						m = alen == k->lens[0] && memcmp(a, k->bytes[0], alen) == 0;
						break;
					case VEXEC_LIKE_PREFIX:
						m = alen >= k->lens[0] && memcmp(a, k->bytes[0], k->lens[0]) == 0;
						break;
					case VEXEC_LIKE_SUFFIX:
						m = alen >= k->lens[0] &&
							memcmp(a + alen - k->lens[0], k->bytes[0], k->lens[0]) == 0;
						break;
					default:	/* VEXEC_LIKE_CONTAINS */
						m = k->lens[0] == 0 ||
							(alen >= k->lens[0] &&
							 vexec_find_bytes(a, alen, k->bytes[0], k->lens[0]) != NULL);
						break;
				}
				break;
			}
		default:
			return true;
	}
	return m != k->negate;
}

/* deform_checked()'s answers */
#define HEAP_KEPT		0
#define HEAP_CHECKED	1		/* dropped by a check */
#define HEAP_JOINED		2		/* dropped by a join's inner keys (X6) */

static inline bool
join_key_passes(VexecHeapReader *hr, int64 key, bool isnull, HeapTupleHeader tup,
				const char *tp, int cached)
{
	hr->jf_checked++;
	if (isnull || !vexec_join_filter_has(hr->jf, key))
		return false;
	if (hr->jf->pair_words)
	{
		int			att = hr->jf->pair_attno - 1;
		CompactAttribute *attr = TupleDescCompactAttr(hr->desc, att);
		int64		second;
		uint64		hash, mask;

		if (att < cached)
		{
			const char *p = tp + attr->attcacheoff;

			second = attr->attlen == 8 ? *(const int64 *) p :
				attr->attlen == 4 ? *(const int32 *) p : *(const int16 *) p;
		}
		else
		{
			HeapTupleData tuple = {0};
			Datum d;

			tuple.t_data = tup;
			d = heap_getattr(&tuple, att + 1, hr->desc, &isnull);
			second = attr->attlen == 8 ? DatumGetInt64(d) :
				attr->attlen == 4 ? DatumGetInt32(d) : DatumGetInt16(d);
		}
		hash = vexec_pair_hash(key, second);
		mask = vexec_pair_bits(hash);
		if (isnull || (hr->jf->pair_words[hash & hr->jf->pair_mask] & mask) != mask)
		{
			hr->jf->pair_removed++;
			return false;
		}
	}
	hr->jf_passed++;
	return true;
}

/*
 * deform() with the checks (above): the tuple kept, or dropped by a check
 * or by a join's inner keys, which then has nothing written into row `row`.
 */
static int
deform_checked(VexecHeapReader *hr, VexecBatch *in, int row, HeapTupleHeader tup,
			   bool page_values, bool check_join)
{
	TupleDesc	desc = hr->desc;
	bool		hasnulls = (tup->t_infomask & HEAP_HASNULL) != 0;
	const uint8 *bp = tup->t_bits;
	const char *tp = (const char *) tup + tup->t_hoff;
	int			natts = Min((int) HeapTupleHeaderGetNatts(tup), desc->natts);
	int			limit = Min(natts, Max(hr->maxattr, hr->check_maxattr));
	int			cached = Min(desc->firstNonCachedOffsetAttr, limit);
	int			first_null = limit;
	int			walked;			/* attributes before it have their offsets */
	int			c = 0;
	int			attnum;
	uint32		off = 0;

	if (hasnulls && limit > 0)
	{
		first_null = first_null_attr(bp, limit);
		cached = Min(cached, first_null);
	}
	walked = cached;
	if (cached > 0)
	{
		CompactAttribute *last = TupleDescCompactAttr(desc, cached - 1);

		off = last->attcacheoff + last->attlen;
	}

	/*
	 * By the steps (build_walk()), where no NULL comes before the deepest
	 * attribute read or checked and the tuple holds it: the checks, each as
	 * the walk reaches its attribute, the offsets of the attributes stepped
	 * on kept; then the columns
	 */
	if (limit == Max(hr->maxattr, hr->check_maxattr) && first_null >= limit)
	{
		int			si = 0;
		int			upto;

		Assert(cached == hr->cwalk_start);

		/* X6: the join's inner keys first */
		if (check_join)
		{
			int			a = hr->jf_att;
			const char *p;
			int64		key;

			if (a < cached)
				p = tp + TupleDescCompactAttr(desc, a)->attcacheoff;
			else
			{
				for (; si < hr->ncwalk && hr->cwalk[si].attnum <= a; si++)
				{
					uint32		at = 0;

					off = walk_step(hr, &hr->cwalk[si], tp, off, &at);
					hr->offs[hr->cwalk[si].attnum] = (int32) at;
				}
				p = tp + hr->offs[a];
			}
			key = hr->jf_typlen == 8 ? *(const int64 *) p :
				hr->jf_typlen == 4 ? *(const int32 *) p : *(const int16 *) p;
			if (!join_key_passes(hr, key, false, tup, tp, cached))
				return HEAP_JOINED;
		}
		/*
		 * A late filter often follows several packed numerics or strings.
		 * Read their one-byte headers directly, keeping the offsets for
		 * surviving rows. Resume the ordinary walk at the first padding
		 * byte, long datum or TOAST pointer. A join may have walked ahead.
		 */
		for (; si < hr->var_prefix; si++)
		{
			const char *p = tp + off;

			if (!VARATT_IS_SHORT(p) || VARATT_IS_EXTERNAL(p))
				break;
			hr->offs[cached + si] = (int32) off;
			off += VARSIZE_SHORT(p);
		}
		for (int i = 0; i < hr->nchecks; i++)
		{
			VexecHeapCheck *k = &hr->checks[i];
			int			a = k->attnum - 1;
			const char *p;

			if (k->mod_off_batches > 0)
				continue;
			if (a < cached)
				p = tp + TupleDescCompactAttr(desc, a)->attcacheoff;
			else
			{
				for (; si < hr->ncwalk && hr->cwalk[si].attnum <= a; si++)
				{
					uint32		at = 0;

					off = walk_step(hr, &hr->cwalk[si], tp, off, &at);
					hr->offs[hr->cwalk[si].attnum] = (int32) at;
				}
				p = tp + hr->offs[a];
			}
			if (!(k->other_attnum ? dates_pass(hr, k, tp, cached, p) : check_passes(k, p)))
			{
				if (unlikely(hr->nchecks > 1))
					VEXEC_COUNT_WORK(rejected[k->kind], 1);
				return HEAP_CHECKED;
			}
		}
		while (c < hr->ncols && hr->attrs[c] <= cached)
		{
			CompactAttribute *cattr = TupleDescCompactAttr(desc, hr->attrs[c] - 1);

			store_value(hr, in, c, row, tp + cattr->attcacheoff, page_values);
			c++;
		}
		upto = si < hr->ncwalk ? hr->cwalk[si].attnum : limit;
		while (c < hr->ncols && hr->attrs[c] <= upto)
		{
			store_value(hr, in, c, row, tp + hr->offs[hr->attrs[c] - 1], page_values);
			c++;
		}
		for (; si < hr->ncwalk && c < hr->ncols; si++)
		{
			const HeapWalkStep *st = &hr->cwalk[si];
			uint32		at = 0;

			off = walk_step(hr, st, tp, off, &at);
			if (st->col >= 0)
			{
				store_value(hr, in, st->col, row, tp + at, page_values);
				c++;
			}
		}
		return HEAP_KEPT;
	}

	/* A nullable or pre-ALTER tuple can still use the dimension's complete
	 * key range before materializing its payload. The date surrogate is
	 * often in the fixed prefix even when several later columns are NULL. */
	if (check_join)
	{
		int a = hr->jf_att;
		int64 key = 0;
		bool isnull = false;

		if (a < cached)
		{
			const char *p = tp + TupleDescCompactAttr(desc, a)->attcacheoff;

			key = hr->jf_typlen == 8 ? *(const int64 *) p :
				hr->jf_typlen == 4 ? *(const int32 *) p : *(const int16 *) p;
		}
		else
		{
			HeapTupleData tuple = {0};
			Datum d;

			tuple.t_data = tup;
			d = heap_getattr(&tuple, a + 1, desc, &isnull);
			if (!isnull)
				key = hr->jf_typlen == 8 ? DatumGetInt64(d) :
					hr->jf_typlen == 4 ? DatumGetInt32(d) : DatumGetInt16(d);
		}
		if (!join_key_passes(hr, key, isnull, tup, tp, cached))
			return HEAP_JOINED;
	}

	/* the checks, the walk going only as deep as the next one asks */
	for (int i = 0; i < hr->nchecks; i++)
	{
		VexecHeapCheck *k = &hr->checks[i];
		int			a = k->attnum - 1;
		const char *p;

		if (k->mod_off_batches > 0)
			continue;
		if (a >= natts)
			continue;			/* a value the tuple lacks: the node decides */
		if (a < cached)
			p = tp + TupleDescCompactAttr(desc, a)->attcacheoff;
		else
		{
			for (attnum = walked; attnum <= a; attnum++)
			{
				CompactAttribute *cattr = TupleDescCompactAttr(desc, attnum);

				if (attnum >= first_null && att_isnull(attnum, bp))
				{
					hr->offs[attnum] = -1;
					continue;
				}
				if (cattr->attlen != -1 || !VARATT_IS_SHORT(tp + off))
					off = TYPEALIGN(cattr->attalignby, off);
				hr->offs[attnum] = (int32) off;
				if (cattr->attlen > 0)
					off += cattr->attlen;
				else if (cattr->attlen == -1)
					off += VARSIZE_ANY(tp + off);
				else
					off += strlen(tp + off) + 1;
			}
			walked = Max(walked, a + 1);
			p = hr->offs[a] < 0 ? NULL : tp + hr->offs[a];
		}
		if (!(k->other_attnum ? dates_pass(hr, k, tp, cached, p) : check_passes(k, p)))
		{
			if (unlikely(hr->nchecks > 1))
				VEXEC_COUNT_WORK(rejected[k->kind], 1);
			return HEAP_CHECKED;
		}
	}

	/* passed: the attributes at fixed offsets, then those the walk passed */
	while (c < hr->ncols && hr->attrs[c] <= cached)
	{
		CompactAttribute *cattr = TupleDescCompactAttr(desc, hr->attrs[c] - 1);

		store_value(hr, in, c, row, tp + cattr->attcacheoff, page_values);
		c++;
	}
	while (c < hr->ncols && hr->attrs[c] <= walked)
	{
		int32		o = hr->offs[hr->attrs[c] - 1];

		if (o < 0)
			store_null(in, c, row);
		else
			store_value(hr, in, c, row, tp + o, page_values);
		c++;
	}

	/* the rest, the walk going on from where the checks left it */
	limit = Min(natts, hr->maxattr);
	if (c < hr->ncols && hr->attrs[c] <= limit)
	{
		for (attnum = walked; attnum < limit && c < hr->ncols; attnum++)
		{
			CompactAttribute *cattr = TupleDescCompactAttr(desc, attnum);
			bool		wanted = hr->attrs[c] == attnum + 1;

			if (attnum >= first_null && att_isnull(attnum, bp))
			{
				if (wanted)
				{
					store_null(in, c, row);
					c++;
				}
				continue;
			}
			if (cattr->attlen != -1 || !VARATT_IS_SHORT(tp + off))
				off = TYPEALIGN(cattr->attalignby, off);
			if (wanted)
			{
				store_value(hr, in, c, row, tp + off, page_values);
				c++;
			}
			if (cattr->attlen > 0)
				off += cattr->attlen;
			else if (cattr->attlen == -1)
				off += VARSIZE_ANY(tp + off);
			else
				off += strlen(tp + off) + 1;
		}
	}

	/* the attributes the tuple lacks: their missing values */
	for (; c < hr->ncols; c++)
	{
		bool		isnull;
		Datum		d = getmissingattr(desc, hr->attrs[c], &isnull);

		store_datum(in, c, row, d, isnull);
	}
	return HEAP_KEPT;
}

/* A VecSort's running bound, checked before a tuple is deformed (H6). */
void
vexec_heap_reader_set_bound(VexecHeapReader *hr, VexecSortBound *bound)
{
	hr->bound = bound;
}

/* Whether a tuple's bound key is strictly past the running bound. */
static bool
past_bound(VexecHeapReader *hr, HeapTupleHeader tup, uint32 len)
{
	VexecSortBound *b = hr->bound;
	HeapTupleData htup;
	MemoryContext old;
	bool		isnull;
	Datum		d;
	int			cmp;

	htup.t_data = tup;
	htup.t_len = len;
	ItemPointerSetInvalid(&htup.t_self);
	htup.t_tableOid = RelationGetRelid(hr->rel);
	old = MemoryContextSwitchTo(b->tmpcxt);
	d = heap_getattr(&htup, b->attno, hr->desc, &isnull);
	cmp = ApplySortComparator(d, isnull, b->value, b->isnull, &b->ssup);
	if (cmp == 0 && b->pair_active)
	{
		d = heap_getattr(&htup, b->second_attno, hr->desc, &isnull);
		cmp = ApplySortComparator(d, isnull, b->second.value, b->second.isnull, &b->second_ssup);
	}
	MemoryContextSwitchTo(old);
	if (++hr->bound_checks >= vexec_batch_rows)
	{
		MemoryContextReset(b->tmpcxt);
		hr->bound_checks = 0;
	}
	if (cmp > 0)
		b->removed++;
	return cmp > 0;
}

/* Bound the per-page offset array for narrow projections. */
#define MAX_CACHED_COLUMNS 8

/* Stop before a NULL bitmap or a missing attribute. The ordinary walk
 * handles that tuple and any validity maps it creates for later rows. */
static pg_always_inline const char *
dense_base(Page page, OffsetNumber lineoff, int attno)
{
	ItemId		lpp = PageGetItemId(page, lineoff);
	HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);

	Assert(ItemIdIsNormal(lpp));
	if (unlikely(HeapTupleHeaderGetNatts(tup) < attno ||
				 (tup->t_infomask & HEAP_HASNULL)))
		return NULL;
	return (const char *) tup + tup->t_hoff;
}

/* One column, optionally paired with a four-byte field. Keep widths,
 * offsets and destinations constant across the page. */
static pg_always_inline int
copy_dense_values(Page page, const OffsetNumber *visible, int take, int attno,
				int off0, int off1, int width, char *dst0, char *dst1)
{
	int			i;

	for (i = 0; i < take; i++)
	{
		const char *base = dense_base(page, visible[i], attno);

		if (unlikely(!base))
			break;
		memcpy(dst0 + (Size) i * width, base + off0, width);
		if (dst1)
			memcpy(dst1 + (Size) i * 4, base + off1, 4);
	}
	return i;
}

/* Copy dense fixed-width values without testing each destination for a
 * validity map on every row. */
static pg_always_inline int
read_dense_run(VexecHeapReader *hr, VexecBatch *in, int row, int take,
			   int ncols, Page page, const int *off, const OffsetNumber *visible)
{
	int			attno = hr->maxattr;
	int			width[MAX_CACHED_COLUMNS];
	char	   *dst[MAX_CACHED_COLUMNS];
	int			i;

	Assert(ncols >= 1 && ncols <= MAX_CACHED_COLUMNS);
	for (int c = 0; c < ncols; c++)
	{
		VexecVec   *v = &in->cols[c];

		width[c] = v->type->typlen;
		if (v->validity || v->shape.stride != width[c] ||
			(width[c] != 2 && width[c] != 4 && width[c] != 8))
			return 0;
		dst[c] = (char *) v->values + (Size) row * width[c];
	}
	/* The four-byte column can precede or follow the other one. */
	if (ncols == 1 || (ncols == 2 && (width[1] == 4 || width[0] == 4)))
	{
		int			v = (ncols == 1 || width[1] == 4) ? 0 : 1;
		int			off1 = ncols == 1 ? 0 : off[1 - v];
		char	   *dst1 = ncols == 1 ? NULL : dst[1 - v];

		if (width[v] == 2)
			return copy_dense_values(page, visible, take, attno, off[v], off1, 2, dst[v], dst1);
		if (width[v] == 4)
			return copy_dense_values(page, visible, take, attno, off[v], off1, 4, dst[v], dst1);
		return copy_dense_values(page, visible, take, attno, off[v], off1, 8, dst[v], dst1);
	}
	for (i = 0; i < take; i++)
	{
		const char *base = dense_base(page, visible[i], attno);

		if (unlikely(!base))
			break;
		for (int c = 0; c < ncols; c++)
		{
			if (width[c] == 2)
				memcpy(dst[c], base + off[c], 2);
			else if (width[c] == 4)
				memcpy(dst[c], base + off[c], 4);
			else
				memcpy(dst[c], base + off[c], 8);
			dst[c] += width[c];
		}
	}
	return i;
}

/* Wide projections can use the same dense loop with a runtime count. */
static pg_noinline int
read_dense_wide(VexecHeapReader *hr, VexecBatch *in, int row, int take,
				Page page, const int *off, const OffsetNumber *visible)
{
	return read_dense_run(hr, in, row, take, hr->ncols, page, off, visible);
}

/* Keep the specialized loops separate from the general tuple walk. */
static pg_noinline int
read_dense_columns(VexecHeapReader *hr, VexecBatch *in, int row, int take,
				   Page page, const int *off, const OffsetNumber *visible)
{
	if (hr->ncols == 1)
		return read_dense_run(hr, in, row, take, 1, page, off, visible);
	if (hr->ncols == 2)
		return read_dense_run(hr, in, row, take, 2, page, off, visible);
	return read_dense_run(hr, in, row, take, 3, page, off, visible);
}

/*
 * For a few fixed-width columns in the cached prefix, bind the offsets
 * once per page. A missing attribute or a NULL in the prefix invalidates
 * the offsets for that tuple. The general walk can create a validity
 * bitmap midway through a page, so subsequent rows still set their bits.
 * The one- and two-column loops can also keep the copy lengths local.
 * Caching more lengths slowed mixed-width projections in the scan tests.
 */
static pg_always_inline void
read_cached_width(VexecHeapReader *hr, VexecBatch *in, int row, int take, int ncols)
{
	HeapScanDesc scan = hr->scan;
	Page		page = BufferGetPage(scan->rs_cbuf);
	int			attno = hr->maxattr;
	int			off[MAX_CACHED_COLUMNS];
	int			len[2];
	const OffsetNumber *visible = scan->rs_vistuples + hr->index;

	Assert(ncols > 0 && ncols <= MAX_CACHED_COLUMNS);
	for (int c = 0; c < ncols; c++)
	{
		off[c] = TupleDescCompactAttr(hr->desc, hr->attrs[c] - 1)->attcacheoff;
		if (ncols <= 2)
			len[c] = in->cols[c].type->typlen;
	}

	if (ncols >= 1)
	{
		int			first = ncols <= 3 ?
			read_dense_columns(hr, in, row, take, page, off, visible) :
			read_dense_wide(hr, in, row, take, page, off, visible);

		visible += first;
		row += first;
		take -= first;
	}
	for (int i = 0; i < take; i++, row++)
	{
		ItemId		lpp = PageGetItemId(page, visible[i]);
		HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);

		Assert(ItemIdIsNormal(lpp));
		if (unlikely(HeapTupleHeaderGetNatts(tup) < attno ||
					 ((tup->t_infomask & HEAP_HASNULL) &&
					  first_null_attr(tup->t_bits, attno) < attno)))
		{
			deform(hr, in, row, tup, false);
			continue;
		}
		for (int c = 0; c < ncols; c++)
		{
			VexecVec   *v = &in->cols[c];
			char	   *dst = (char *) v->values + (Size) row * v->shape.stride;

			copy_fixed(dst, (const char *) tup + tup->t_hoff + off[c],
					   ncols <= 2 ? len[c] : v->type->typlen);
			if (v->validity)
				vexec_bit_set(v->validity, row);
		}
	}
}

/* Keep the larger unrolled loop out of the one- and two-column reader. */
static pg_noinline void
read_cached_three(VexecHeapReader *hr, VexecBatch *in, int row, int take)
{
	read_cached_width(hr, in, row, take, 3);
}

/* Dispatch once per page so the compiler can unroll the column loop for
 * common narrow projections. Keep the same tuple checks in every case. */
static pg_noinline void
read_cached_columns(VexecHeapReader *hr, VexecBatch *in, int row, int take)
{
	if (hr->ncols == 1)
		read_cached_width(hr, in, row, take, 1);
	else if (hr->ncols == 2)
		read_cached_width(hr, in, row, take, 2);
	else if (hr->ncols == 3)
		read_cached_three(hr, in, row, take);
	else
		read_cached_width(hr, in, row, take, hr->ncols);
}

/* A varlena alone, with an earlier cached field, or with the adjacent
 * varlena preceding it. Only the first variable length is needed. */
static inline bool
page_columns_possible(const VexecHeapReader *hr)
{
	int			start = hr->walk_start;

	if (hr->ncols < 1 || hr->ncols > 2 || hr->kinds[hr->ncols - 1] != HC_VARLENA_PAGE ||
		hr->need_tid || hr->checks_now || hr->jf_now || hr->bound != NULL)
		return false;
	if (hr->maxattr != start + 1 &&
		!(hr->maxattr == start + 2 && TupleDescCompactAttr(hr->desc, start)->attlen == -1))
		return false;
	if (hr->ncols == 1)
		return true;
	return (hr->attrs[0] <= start && hr->kinds[0] == HC_FIXED) ||
		(hr->attrs[0] == start + 1 && hr->kinds[0] == HC_VARLENA_PAGE);
}

/* The first varlena after the cached prefix can start at a different
 * alignment in each row (short and external values need no padding).
 * Bind the end of the prefix once and keep the original Datum pointer.
 * Only called on pages the batch will pin. */
static pg_always_inline void
read_page_values(VexecHeapReader *hr, VexecBatch *in, int row, int take, bool fixed)
{
	HeapScanDesc scan = hr->scan;
	Page		page = BufferGetPage(scan->rs_cbuf);
	const OffsetNumber *visible = scan->rs_vistuples + hr->index;
	int			start = hr->walk_start;
	int			align = TupleDescCompactAttr(hr->desc, start)->attalignby;
	int			last = hr->maxattr - 1;
	int			lastalign = TupleDescCompactAttr(hr->desc, last)->attalignby;
	uint32		off = 0;
	VexecVec   *first = hr->ncols == 2 ? &in->cols[0] : NULL;
	VexecVec   *v = &in->cols[hr->ncols - 1];
	Datum	   *values = v->values;
	int			fixedoff = fixed ? TupleDescCompactAttr(hr->desc, hr->attrs[0] - 1)->attcacheoff : 0;

	if (start > 0)
	{
		CompactAttribute *prev = TupleDescCompactAttr(hr->desc, start - 1);

		off = prev->attcacheoff + prev->attlen;
	}
	for (int i = 0; i < take; i++, row++)
	{
		ItemId		lpp = PageGetItemId(page, visible[i]);
		HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);
		const char *base;
		uint32		at;

		Assert(ItemIdIsNormal(lpp));
		if (unlikely(HeapTupleHeaderGetNatts(tup) < hr->maxattr ||
					 (tup->t_infomask & HEAP_HASNULL)))
		{
			deform(hr, in, row, tup, true);
			continue;
		}
		base = (const char *) tup + tup->t_hoff;
		if (fixed)
		{
			char *dst = (char *) first->values + (Size) row * first->shape.stride;

			copy_fixed(dst, base + fixedoff, first->type->typlen);
			if (first->validity)
				vexec_bit_set(first->validity, row);
		}
		at = att_pointer_alignby(off, align, -1, base + off);
		if (start != last)
		{
			if (!fixed && first)
			{
				((Datum *) first->values)[row] = PointerGetDatum(base + at);
				if (first->validity)
					vexec_bit_set(first->validity, row);
			}
			at += VARSIZE_ANY(base + at);
			at = att_pointer_alignby(at, lastalign, -1, base + at);
		}
		values[row] = PointerGetDatum(base + at);
		if (v->validity)
			vexec_bit_set(v->validity, row);
	}
}

static pg_noinline void
read_page_columns(VexecHeapReader *hr, VexecBatch *in, int row, int take)
{
	if (hr->ncols == 2 && hr->kinds[0] == HC_FIXED)
		read_page_values(hr, in, row, take, true);
	else
		read_page_values(hr, in, row, take, false);
}

/* Common entry conditions for the packed page loops. Both can reject
 * rows before materializing any of the projected prefix columns. */
static bool
packed_start(const VexecHeapReader *hr, uint32 *start)
{
	if (!hr->checks_now || hr->var_prefix == 0 || hr->jf_now || hr->need_tid || hr->bound != NULL)
		return false;
	*start = 0;
	if (hr->cwalk_start > 0)
	{
		CompactAttribute *prev = TupleDescCompactAttr(hr->desc, hr->cwalk_start - 1);

		*start = prev->attcacheoff + prev->attlen;
	}
	return true;
}

/* Zero is also a valid start offset. A nonempty short prefix always
 * finishes at a positive offset, so zero signals the ordinary walk. */
static inline uint32
packed_offset(const VexecHeapReader *hr, HeapTupleHeader tup, uint32 off)
{
	const char *base = (const char *) tup + tup->t_hoff;

	if (unlikely((tup->t_infomask & HEAP_HASNULL) ||
				 HeapTupleHeaderGetNatts(tup) < hr->check_maxattr))
		return 0;
	for (int j = 0; j < hr->var_prefix; j++)
	{
		const char *p = base + off;

		if (unlikely(!VARATT_IS_SHORT(p) || VARATT_IS_EXTERNAL(p)))
			return 0;
		off += VARSIZE_SHORT(p);
	}
	return off;
}

/* Constant bounds on a signed four-byte attribute following a packed
 * prefix. A range miss needs neither a list of offsets nor any Datums. */
typedef struct HeapPackedRange
{
	uint32		start;
	uint32		align;
	uint32		low;
	uint32		width;
	uint32		skip;
	bool		recheck;
} HeapPackedRange;

static bool
packed_range(const VexecHeapReader *hr, HeapPackedRange *range)
{
	int64		lower = PG_INT32_MIN;
	int64		upper = PG_INT32_MAX;
	int			first = hr->cwalk_start + hr->var_prefix + 1;
	int			attnum = 0;

	range->recheck = false;
	for (int i = 0; i < hr->nchecks; i++)
	{
		const VexecHeapCheck *k = &hr->checks[i];
		int64		v;

		/* A column comparison is not a constant bound. Leave it and
		 * any trailing byte predicates to the checked walk on hits. */
		if (k->other_attnum || k->kind == VEXEC_CHECK_BYTES)
		{
			range->recheck = true;
			continue;
		}
		if (attnum == 0)
			attnum = k->attnum;

		if (k->kind != VEXEC_CHECK_INT || k->attnum != attnum || k->attlen != 4 ||
			k->is_unsigned || k->negate || k->nvalues != 1)
			return false;
		v = k->ints[0];
		if (v < PG_INT32_MIN || v > PG_INT32_MAX)
			return false;
		switch (k->cmp)
		{
			case COMPARE_GE:
			case COMPARE_GT:
				lower = Max(lower, v + (k->cmp == COMPARE_GT));
				break;
			case COMPARE_LE:
			case COMPARE_LT:
				upper = Min(upper, v - (k->cmp == COMPARE_LT));
				break;
			case COMPARE_EQ:
				lower = Max(lower, v);
				upper = Min(upper, v);
				break;
			default:
				return false;
		}
	}
	/* Avoid a second walk for potentially broad, one-sided filters. */
	if (range->recheck && (lower == PG_INT32_MIN || upper == PG_INT32_MAX))
		return false;
	if (attnum < first || lower > upper)
		return false;
	/* Once aligned, consecutive int32 values have fixed displacements
	 * from the end of the packed prefix, even if it varies by row. */
	range->align = TupleDescCompactAttr(hr->desc, attnum - 1)->attalignby;
	for (int a = first; a < attnum; a++)
	{
		CompactAttribute *attr = TupleDescCompactAttr(hr->desc, a - 1);

		if (attr->attlen != 4 || attr->attalignby != range->align || range->align > 4)
			return false;
	}
	range->skip = (attnum - first) * sizeof(int32);
	/* Unsigned subtraction maps [lower, upper] to [0, width] even
	 * across zero. Compute both inclusive endpoints in int64 first. */
	range->low = (uint32) lower;
	range->width = (uint32) (upper - lower);
	return true;
}

/* Stop before the first tuple needing the full walk. The caller
 * processes it and the rest of this page with the usual checks. */
static pg_noinline int
read_packed_range(VexecHeapReader *hr, VexecBatch *in, int row, int take,
				  bool page_values, const HeapPackedRange *range, int *consumed)
{
	HeapScanDesc scan = hr->scan;
	Page		page = BufferGetPage(scan->rs_cbuf);
	const OffsetNumber *visible = scan->rs_vistuples + hr->index;
	int			misses = 0;
	int			i;

	for (i = 0; i < take; i++)
	{
		ItemId		lpp = PageGetItemId(page, visible[i]);
		HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);
		const char *base = (const char *) tup + tup->t_hoff;
		uint32		off = packed_offset(hr, tup, range->start);
		uint32		value;

		Assert(ItemIdIsNormal(lpp));
		if (unlikely(off == 0))
			break;
		memcpy(&value, base + TYPEALIGN(range->align, off) + range->skip, sizeof(value));
		if (value - range->low > range->width)
		{
			misses++;
			continue;
		}
		/* Revisit the prefix only for survivors. No offsets to save on
		 * rejected rows, even when several prefix columns are projected. */
		if (range->recheck)
		{
			if (deform_checked(hr, in, row, tup, page_values, false) == HEAP_KEPT)
				row++;
		}
		else
			deform(hr, in, row++, tup, page_values);
	}
	/* deform_checked accounts for any further multi-check rejections. */
	if (hr->nchecks > 1)
		VEXEC_COUNT_WORK(rejected[VEXEC_CHECK_INT], misses);
	*consumed = i;
	return row;
}

/* Adjacent byte equalities after one run of unneeded fixed fields.
 * Its end offsets already account for padding at every alignment. */
static const HeapWalkStep *
packed_gap(const VexecHeapReader *hr)
{
	const HeapWalkStep *gap;
	int			first = hr->checks[0].attnum;

	if (hr->var_prefix >= hr->ncwalk)
		return NULL;
	gap = &hr->cwalk[hr->var_prefix];
	if (!gap->natts || gap->attnum + gap->natts != first - 1)
		return NULL;
	for (int i = 0; i < hr->nchecks; i++)
	{
		const VexecHeapCheck *k = &hr->checks[i];

		if (k->kind != VEXEC_CHECK_BYTES || k->negate || k->attnum != first + i)
			return NULL;
	}
	return gap;
}

static pg_noinline int
read_packed_bytes(VexecHeapReader *hr, VexecBatch *in, int row, int take,
				  bool page_values, uint32 start, const HeapWalkStep *gap, int *consumed)
{
	HeapScanDesc scan = hr->scan;
	Page		page = BufferGetPage(scan->rs_cbuf);
	const OffsetNumber *visible = scan->rs_vistuples + hr->index;
	int			first = row;
	int			i;

	for (i = 0; i < take; i++)
	{
		ItemId		lpp = PageGetItemId(page, visible[i]);
		HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);
		const char *base = (const char *) tup + tup->t_hoff;
		uint32		off = packed_offset(hr, tup, start);
		int			j;

		Assert(ItemIdIsNormal(lpp));
		if (unlikely(off == 0))
			break;
		off = (off & ~(uint32) 7) + gap->end[off & 7];
		for (j = 0; j < hr->nchecks; j++)
		{
			const char *p = base + off;

			if (unlikely(!VARATT_IS_SHORT(p) || VARATT_IS_EXTERNAL(p)))
				goto done;
			if (!matches_bytes(&hr->checks[j], VARDATA_SHORT(p),
							   VARSIZE_SHORT(p) - VARHDRSZ_SHORT))
				break;
			off += VARSIZE_SHORT(p);
		}
		if (j == hr->nchecks)
			deform(hr, in, row++, tup, page_values);
	}
done:
	if (hr->nchecks > 1)
		VEXEC_COUNT_WORK(rejected[VEXEC_CHECK_BYTES], i - (row - first));
	*consumed = i;
	return row;
}

/*
 * A selective decimal prefix often rejects a whole page. Walk its visible
 * offsets without dispatching the general tuple checks for each miss.
 * Leave the first match, short tuple or NULL bitmap and the rest of that
 * page to the ordinary loop, including TID and page pin handling.
 */
static pg_noinline int
skip_integer_like_misses(const VexecHeapCheck *check, int offset, Page page,
						 const OffsetNumber *visible, int take)
{
	int			i;

	for (i = 0; i < take; i++)
	{
		ItemId		lpp = PageGetItemId(page, visible[i]);
		HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);
		const char *p;

		Assert(ItemIdIsNormal(lpp));
		if ((tup->t_infomask & HEAP_HASNULL) || HeapTupleHeaderGetNatts(tup) < check->attnum)
			break;
		p = (const char *) tup + tup->t_hoff + offset;
		if (vexec_integer_like_matches(check->int_like, check_int(check, p)))
			break;
	}
	return i;
}

/*
 * The scan's next batch into `in`, whose columns are the reader's, in
 * their build shapes: up to vexec.batch_rows visible rows, from as many
 * pages as they take.  False at the end.
 */
bool
vexec_heap_reader_next(VexecHeapReader *hr, VexecBatch *in, int max_rows,
					   const VexecLayoutConfig *layout)
{
	HeapScanDesc scan = hr->scan;
	bool		deforms = hr->ncols > 0 || hr->need_tid;
	bool		cached_columns;
	HeapJoinFilter extra_checks[MAX_HEAP_JOIN_FILTERS];
	int			nextra = 0;
	int			check_offset = -1;
	int			join_offset = -1;
	HeapPackedRange range;
	bool		use_range = false;
	const HeapWalkStep *gap = NULL;
	int			row = 0;
	int			dropped = 0;	/* rows the checks dropped */
	int64		prior = hr->prefiltered;
	int			limit;
	int			i;

	/* the last batch is done with: its pages go, the current one stays */
	release_pins(hr);
	hr->page_values = false;

	vexec_batch_reset(in);
	if (hr->done)
		return false;
	checks_for_batch(hr);
	if (deforms)
		vexec_batch_begin_scaled_rows(in, max_rows, layout);
	/* F24: the batch's room, or the setting's rows where no column is made */
	limit = deforms ? in->room : max_rows;

	/* X6: the join's keys this batch, unless its switch has them off */
	hr->jf_now = false;
	if (hr->jf != NULL && hr->jf->active && deforms)
	{
		if (hr->jf->off > 0)
		{
			hr->jf->off--;
			hr->jf->off_batches++;
		}
		else
			hr->jf_now = true;
	}
	hr->jf_checked = 0;
	hr->jf_passed = 0;
	if (hr->jf_now && hr->jf_typlen == 4 && hr->jf->bits != NULL &&
		hr->jf->pair_words == NULL && hr->jf_att < hr->desc->firstNonCachedOffsetAttr)
		join_offset = TupleDescCompactAttr(hr->desc, hr->jf_att)->attcacheoff;
	if (hr->extra_join_filters != NULL)
		nextra = heap_join_filters_for_batch(hr, extra_checks);
	if (nextra == 0 && packed_start(hr, &range.start))
	{
		if (hr->checks[0].kind == VEXEC_CHECK_BYTES)
			gap = packed_gap(hr);
		else
			use_range = packed_range(hr, &range);
	}

	/* Which filters are active can change between batches. Bind a single
	 * fixed offset here, before visiting the pages in this batch. */
	if (hr->checks_now && !hr->jf_now && hr->nchecks == 1 &&
		!hr->checks[0].other_attnum &&
		hr->checks[0].attnum <= hr->desc->firstNonCachedOffsetAttr)
		check_offset = TupleDescCompactAttr(hr->desc, hr->checks[0].attnum - 1)->attcacheoff;

	cached_columns = hr->ncols > 0 && hr->ncols <= MAX_CACHED_COLUMNS &&
		hr->walk_start == hr->maxattr && !hr->need_tid &&
		!hr->checks_now && !hr->jf_now && hr->bound == NULL && nextra == 0;
	for (i = 0; cached_columns && i < hr->ncols; i++)
		cached_columns = hr->kinds[i] == HC_FIXED;

	while (row < limit)
	{
		uint32		take;
		Page		page;

		if (!hr->on_page || hr->index >= scan->rs_ntuples)
		{
			/*
			 * The page before is kept for the batch where the batch points
			 * into it, which it does only while it holds fewer pins than it
			 * may (below).
			 */
			if (!next_page(hr))
			{
				hr->done = true;
				break;
			}
			continue;			/* a page with no visible tuple is passed */
		}

		take = Min(scan->rs_ntuples - hr->index, (uint32) (limit - row));
		VEXEC_COUNT_WORK(heap_examined, take);
		if (cached_columns)
		{
			read_cached_columns(hr, in, row, take);
			row += take;
		}
		else if (deforms)
		{
			bool		page_values = hr->any_page_values &&
				(hr->page_values || hr->npins < hr->maxpins);
			bool		bounded = hr->bound != NULL && hr->bound->active;
			bool		copies = hr->any_page_values && !page_values;
			int			out = row;

			if (nextra == 0 && page_values && page_columns_possible(hr))
			{
				read_page_columns(hr, in, row, take);
				hr->page_values = true;
				row += take;
				hr->index += take;
				continue;
			}
			page = BufferGetPage(scan->rs_cbuf);
			i = 0;
			if (use_range || gap)
			{
				int			rejected;

				if (gap)
					out = read_packed_bytes(hr, in, row, take, page_values, range.start, gap, &i);
				else
					out = read_packed_range(hr, in, row, take, page_values, &range, &i);
				rejected = i - (out - row);
				hr->prefiltered += rejected;
				dropped += rejected;
			}
			else if (check_offset >= 0 && !bounded && nextra == 0 &&
				hr->checks->kind == VEXEC_CHECK_INT_LIKE && !hr->checks->int_like->modulus)
			{
				i = skip_integer_like_misses(hr->checks, check_offset, page,
											 scan->rs_vistuples + hr->index, take);
				hr->prefiltered += i;
				dropped += i;
			}
			for (; i < (int) take; i++)
			{
				OffsetNumber lineoff = scan->rs_vistuples[hr->index + i];
				ItemId		lpp = PageGetItemId(page, lineoff);
				HeapTupleHeader tup = (HeapTupleHeader) PageGetItem(page, lpp);
				bool		check_join = hr->jf_now;

				Assert(ItemIdIsNormal(lpp));
				if (bounded && past_bound(hr, tup, ItemIdGetLength(lpp)))
					continue;
				if (nextra > 0 && !heap_join_filters_pass(extra_checks, nextra, tup))
				{
					dropped++;
					continue;
				}
				/*
				 * Reject bitmap misses before entering the attribute walk.
				 * NULLs and missing attributes still need the ordinary check.
				 */
				if (join_offset >= 0 && !(tup->t_infomask & HEAP_HASNULL) &&
					hr->jf_att < HeapTupleHeaderGetNatts(tup))
				{
					VexecJoinFilter *f = hr->jf;
					int32		key = *(const int32 *) ((const char *) tup + tup->t_hoff + join_offset);
					uint64		idx = (uint64) key - (uint64) f->min;

					hr->jf_checked++;
					if (idx > (uint64) f->max - (uint64) f->min ||
						!vexec_bit(f->bits, idx))
					{
						f->removed++;
						dropped++;
						continue;
					}
					hr->jf_passed++;
					check_join = false;
				}
				/* A single cached check can reject the tuple before entering
				 * the general attribute walk. Older tuples can lack the
				 * attribute even at a known offset. */
				if ((!hr->checks_now && !check_join) ||
					(check_offset >= 0 && !(tup->t_infomask & HEAP_HASNULL) &&
					 hr->checks[0].attnum <= HeapTupleHeaderGetNatts(tup)))
				{
					if (check_offset >= 0 &&
						!check_passes(hr->checks, (const char *) tup + tup->t_hoff + check_offset))
					{
						hr->prefiltered++;
						dropped++;
						continue;
					}
					deform(hr, in, out, tup, page_values);
				}
				else
				{
					int			kept = deform_checked(hr, in, out, tup, page_values, check_join);

					if (kept != HEAP_KEPT)
					{
						if (kept == HEAP_JOINED)
							hr->jf->removed++;
						else
							hr->prefiltered++;
						dropped++;
						continue;
					}
				}
				if (hr->need_tid)
				{
					VexecVec   *v = &in->cols[hr->ncols];

					ItemPointerSet((ItemPointer) ((char *) v->values +
												  (Size) out * v->shape.stride),
								   scan->rs_cblock, lineoff);
				}
				out++;
			}
			if (page_values && out > row)
				hr->page_values = true;
			if (copies && out > row)
				hr->copied_pages++;
			row = out;
		}
		else
			row += take;
		hr->index += take;
	}

	/* X6: off for VEXEC_JOIN_FILTER_OFF batches where it kept over 70% */
	if (hr->jf_now && hr->jf_checked > 0 &&
		(int64) hr->jf_passed * 10 > (int64) hr->jf_checked * 7)
		hr->jf->off = VEXEC_JOIN_FILTER_OFF;
	for (i = 0; i < nextra; i++)
	{
		HeapJoinFilter *check = &extra_checks[i];

		check->filter->removed += check->removed;
		if ((int64) check->removed * 10 < (int64) check->checked * 3)
			check->filter->off = VEXEC_JOIN_FILTER_OFF;
	}

	/*
	 * the rows the access method returned, in the table's statistics: as
	 * getnextslot counts them, the checks' too, which the scan's quals
	 * reject after the access method returns them
	 */
	if (unlikely(vexec_active_profile != NULL))
	{
		/* One check accounts for all prefilter drops, including page skips. */
		if (hr->nchecks == 1)
			vexec_active_profile->rejected[hr->checks->kind] += hr->prefiltered - prior;
		vexec_active_profile->heap_read = true;
		vexec_active_profile->columns_deformed += (int64) row * hr->ncols;
	}
	if (dropped > 0 && !hr->bitmap && pgstat_should_count_relation(hr->rel))
		hr->rel->pgstat_info->counts.tuples_returned += dropped;
	if (row == 0)
		return false;
	in->nrows = row;
	for (i = 0; i < in->ncols; i++)
		in->cols[i].nvalues = row;

	/*
	 * the rows handed, in the table's statistics, as getnextslot counts them;
	 * a bitmap scan's are counted as fetched, as their pages are taken
	 */
	if (!hr->bitmap && pgstat_should_count_relation(hr->rel))
		hr->rel->pgstat_info->counts.tuples_returned += row;
	return true;
}

/* The scan was rescanned (table_rescan): start again from its first page. */
void
vexec_heap_reader_rescan(VexecHeapReader *hr)
{
	release_pins(hr);
	hr->on_page = false;
	hr->page_values = false;
	hr->index = 0;
	hr->done = false;
	/* A new outer parameter can change the distribution completely. */
	for (int i = 0; i < hr->nchecks; i++)
	{
		hr->checks[i].mod_off_batches = 0;
		hr->checks[i].mod_checked = hr->checks[i].mod_passed = 0;
	}
	hr->checks_now = hr->nchecks > 0;
}

void
vexec_heap_reader_modulo_stats(VexecHeapReader *hr, uint64 *checked, uint64 *skipped)
{
	*checked = *skipped = 0;
	for (int i = 0; i < hr->nchecks; i++)
	{
		*checked += hr->checks[i].mod_total;
		*skipped += hr->checks[i].mod_skipped_batches;
	}
}

/* The scan ends: let go of every page but the scan's own, which it ends. */
void
vexec_heap_reader_end(VexecHeapReader *hr)
{
	release_pins(hr);
}

/* Pages read, for EXPLAIN ANALYZE. */
int64
vexec_heap_reader_pages(VexecHeapReader *hr)
{
	return hr->pages;
}

/* The batches' pins, and the pages past them, for EXPLAIN ANALYZE. */
void
vexec_heap_reader_pin_stats(VexecHeapReader *hr, int *maxpins, int64 *copied)
{
	*maxpins = hr->maxpins;
	*copied = hr->copied_pages;
}

/* A bitmap scan's exact and lossy pages, as heap's callback counted them. */
void
vexec_heap_reader_bitmap_pages(VexecHeapReader *hr, uint64 *exact, uint64 *lossy)
{
	*exact = hr->exact_pages;
	*lossy = hr->lossy_pages;
}
