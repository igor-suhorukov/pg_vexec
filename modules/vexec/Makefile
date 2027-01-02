# SPDX-License-Identifier: Apache-2.0
#
# vexec, built by PGXS against an installed PostgreSQL 19 (pg_vector_executor.md
# §3.2): vanilla REL_19_STABLE, or the port's patched server.  It needs none
# of the port's modules to build, and finds them only through rendezvous
# variables at run time.  The port's headers it compiles against are copies,
# in pgxs/include, which test/vexec/checks/headers.sh keeps equal to the
# port's originals byte for byte.
#
#   make PG_CONFIG=/usr/local/pgsql/bin/pg_config
#   make PG_CONFIG=... install
#   make PG_CONFIG=... installcheck    (against a server with vexec preloaded,
#                                       and vexec_testpack, the kernel pack of
#                                       the tests, before it: vexec_packs)

MODULE_big = vexec
OBJS = \
	vexec.o \
	batch/batch.o \
	batch/convert.o \
	batch/export.o \
	batch/numeric.o \
	batch/rows.o \
	batch/types.o \
	egress/embedding.o \
	egress/ingest.o \
	egress/params.o \
	egress/receiver.o \
	egress/remote.o \
	egress/routine.o \
	egress/run.o \
	egress/ctas.o \
	exec/adaptive.o \
	exec/aggsizes.o \
	exec/frequent.o \
	exec/condcache.o \
	exec/devasked.o \
	exec/exchange.o \
	exec/aggtrans.o \
	exec/buffer_udf.o \
	exec/batch_agg.o \
	exec/vector_udf.o \
	exec/window_aggregate.o \
	exec/direct_window.o \
	exec/window_udf.o \
	exec/device.o \
	exec/methods.o \
	exec/node.o \
	exec/pool.o \
	exec/vecagg.o \
	exec/vecaggjoin.o \
	exec/vecforeign.o \
	exec/fdw_adapter.o \
	exec/vecingest.o \
	exec/vecinsert.o \
	exec/vechashjoin.o \
	exec/vecmotion.o \
	exec/vecrepart.o \
	exec/vecresult.o \
	exec/vecscan.o \
	exec/vecsort.o \
	exec/streamwindow.o \
	exec/foreignwindow.o \
	exec/spatial.o \
	exec/paircount.o \
	exec/setproject.o \
	exec/table_udf.o \
	exec/series.o \
	exec/interval.o \
	exec/indexreuse.o \
	exec/trajectory.o \
	exec/trajectory_bounds.o \
	exec/trajectory_metrics.o \
	exec/vecwindow.o \
	expr/batch_udf.o \
	expr/compile.o \
	expr/eval.o \
	expr/k_arith.o \
	expr/k_compare.o \
	expr/k_datetime.o \
	expr/k_numeric.o \
	expr/k_text.o \
	expr/k_intlike.o \
	expr/k_regex.o \
	expr/k_nested.o \
	expr/inset.o \
	expr/kernels.o \
	expr/packs.o \
	expr/strsearch.o \
	ipc/flatbuf.o \
	ipc/read.o \
	ipc/write.o \
	motion/cdbhash.o \
	motion/frame.o \
	motion/gpcore.o \
	plan/foreign.o \
	plan/shape.o \
	plan/pivot.o \
	plan/window_udf.o \
	plan/neighbors.o \
	plan/factmeasures.o \
	plan/sharedims.o \
	plan/shareinput.o \
	plan/setcounts.o \
	plan/rollup.o \
	plan/buckets.o \
	plan/countmerge.o \
	plan/ctefilter.o \
	plan/feedback.o \
	plan/factjoin.o \
	plan/correlated.o \
	plan/agg.o \
	plan/groupcasts.o \
	plan/filtercasts.o \
	plan/build.o \
	plan/check.o \
	plan/cost.o \
	plan/explain.o \
	plan/ingest.o \
	plan/invariants.o \
	plan/lazyexprs.o \
	plan/insert.o \
	plan/join.o \
	plan/membership.o \
	plan/motion.o \
	plan/oracle.o \
	plan/orca.o \
	plan/transfer.o \
	plan/paths.o \
	plan/temporal.o \
	plan/reasons.o \
	plan/sort.o \
	plan/window.o \
	source/heap.o \
	source/prefilter.o \
	source/registry.o \
	exec/asof.o \
	exec/geography_distance.o
PGFILEDESC = "vexec - a vectorized planner and executor for PostgreSQL 19"

EXTENSION = vexec
DATA = vexec--1.0.sql vexec--1.0--1.1.sql vexec--1.1--1.2.sql vexec--1.2--1.3.sql vexec--1.3--1.4.sql vexec--1.4--1.5.sql vexec--1.5--1.6.sql vexec--1.6--1.7.sql vexec--1.7--1.8.sql vexec--1.8--1.9.sql
DATA += vexec--1.9--1.10.sql

# The batch-source contract, for storage modules built elsewhere, the
# kernel packs' registry, for packs built elsewhere, and the egress API, for
# an extension that serves Arrow to clients (V10): installed into the
# server's include directory, under extension/vexec/.
HEADERS = ../../include/vexec_copy.h ../../include/vexec_fdw.h ../../include/vexec_fdw_writer.h ../../include/vexec_table.h ../../include/vexec_window.h batch/arrow_abi.h ../../include/vexec_vector.h ../../include/vexec_source.h ../../include/vexec_kernels.h ../../include/vexec_egress.h \
	../../include/vexec_sink.h ../../include/vexec_device.h ../../include/vexec_device_format.h \
	../../include/vexec_resource.h ../../include/vexec_kmeans.h ../../include/vexec_custom.h \
	../../include/vexec_hashjoin.h

REGRESS = vexec_settings vexec_oracle vexec_explain vexec_layouts vexec_ipc vexec_egress vexec_ingest vexec_insert vexec_frames vexec_scan vexec_agg vexec_join vexec_heap vexec_sort vexec_packs vexec_source vexec_regex vexec_otel vexec_rewrites vexec_invariants vexec_indexpaths vexec_costs vexec_prefix vexec_short_queries vexec_limits
REGRESS += vexec_asof
REGRESS += vexec_series
REGRESS += vexec_buffer_udf
REGRESS += vexec_table_udf
REGRESS += vexec_within_group vexec_window_aggregate vexec_direct_window
REGRESS += vexec_batch_udf vexec_batch_agg vexec_vector_udf vexec_ordered_udf vexec_partial_udf
REGRESS += vexec_lazyexprs
REGRESS += vexec_arithmetic
REGRESS += vexec_fused_agg
REGRESS += vexec_agg_memory
REGRESS += vexec_packed_sort
REGRESS += vexec_hash_window
REGRESS += vexec_text_sort
REGRESS += vexec_stream_text
REGRESS += vexec_operator_parallelism
REGRESS += vexec_agg_input
REGRESS += vexec_length_reverse
REGRESS += vexec_distinct_budget
REGRESS += vexec_group_casts
REGRESS += vexec_filter_casts
REGRESS += vexec_batch_membership
REGRESS += vexec_lateral_probe
REGRESS += vexec_text_metadata
REGRESS += vexec_array_memory
REGRESS += vexec_modulo_prefilter
REGRESS += vexec_dense_minmax
REGRESS += vexec_dense_bigint
REGRESS += vexec_bridge
REGRESS += vexec_feedback
REGRESS += vexec_heap_cache
REGRESS += vexec_rollup
REGRESS += vexec_adaptive vexec_topgroups

PG_CPPFLAGS = -I$(srcdir) -I$(srcdir)/pgxs/include -I$(srcdir)/../../include
OBJS += expr/k_fused.o

PG_CONFIG ?= pg_config
# A server-only installation can omit the libpq development headers.
ifneq ($(wildcard $(shell $(PG_CONFIG) --includedir)/libpq-fe.h),)
PG_CPPFLAGS += -I$(shell $(PG_CONFIG) --includedir) -DVEXEC_HAVE_LIBPQ
SHLIB_LINK += -L$(shell $(PG_CONFIG) --libdir) -lpq
endif
# Experimental resident spatial index. Rebuild from clean objects when switching.
ifeq ($(VEXEC_SPATIAL_GRID),1)
OBJS += exec/spatial_grid.o
PG_CPPFLAGS += -DVEXEC_SPATIAL_GRID
endif

PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

vexec.o vexec.bc: $(srcdir)/../../include/vexec_project.h $(srcdir)/vexec.h

VEXEC_ROOT ?= $(srcdir)/../..
notice_package = pg_vexec
include $(VEXEC_ROOT)/modules/notices.mk
uninstall: uninstall-notices

batch/batch.o egress/run.o exec/vecagg.o exec/vechashjoin.o exec/vecsort.o \
	exec/vecwindow.o exec/foreignwindow.o: $(srcdir)/../../include/vexec_resource.h

# These callers allocate or decode VexecSortPlan across object files.
exec/vecsort.o plan/sort.o plan/check.o plan/join.o \
	exec/vecsort.bc plan/sort.bc plan/check.bc plan/join.bc: $(srcdir)/exec/exec.h

# These callers share transition arrays and participant-local counter layouts.
exec/aggtrans.o exec/batch_agg.o exec/vecagg.o exec/window_aggregate.o \
exec/aggtrans.bc exec/batch_agg.bc exec/vecagg.bc exec/window_aggregate.bc: $(srcdir)/exec/aggtrans.h
profile_users = batch/batch batch/rows exec/node exec/vecagg exec/vecscan exec/vecsort exec/vecwindow source/heap
$(addsuffix .o,$(profile_users)) $(addsuffix .bc,$(profile_users)): $(srcdir)/exec/profile.h

# Let the compiler vectorize reductions and integer series fills, using
# the same optional flags as PostgreSQL's numeric.o.
exec/aggtrans.o exec/series.o: CFLAGS += $(CFLAGS_VECTORIZE)
