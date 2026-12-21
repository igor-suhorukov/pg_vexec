# SPDX-License-Identifier: Apache-2.0
# Build after the matching Parquet image and Dockerfile.cluster.
# docker build -f docker/simple/Dockerfile.ml -t pg_vexec:19-ml .
ARG BASE_IMAGE=pg_vexec:19-parquet
ARG CLUSTER_IMAGE=pg_vexec:19-cluster
FROM ${CLUSTER_IMAGE} AS cluster

# pg_knowledge_base loads its Rust SPARQL engine on the first query.
FROM rust:1.99-trixie AS kb-engine
ARG PG_KNOWLEDGE_BASE_COMMIT=7ed1e4c115929f4e4fba6ee7b21a9cab022abf25
WORKDIR /src
RUN git init -q \
 && git fetch -q --depth 1 https://github.com/igor-suhorukov/pg_knowledge_base.git "$PG_KNOWLEDGE_BASE_COMMIT" \
 && git checkout -q --detach FETCH_HEAD
RUN cargo build --locked --release --manifest-path engine/Cargo.toml --target-dir /target

# Build from engine/ so Cargo picks up Lance's target-specific compiler flags.
FROM rust:1.99-trixie AS lance-engine
RUN sed -i 's|http://|https://|g' /etc/apt/sources.list.d/* \
 && apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        protobuf-compiler libprotobuf-dev cmake clang libclang-dev pkg-config
ARG PG_LANCE_TAM_COMMIT=fe935457c3a412d15c696deb2ce6acedcc6f0ae0
WORKDIR /src
RUN git init -q \
 && git fetch -q --depth 1 https://github.com/igor-suhorukov/pg_lance_tam.git "$PG_LANCE_TAM_COMMIT" \
 && git checkout -q --detach FETCH_HEAD
RUN cd engine && cargo build --locked --release --target-dir /target

FROM ${BASE_IMAGE} AS build
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential libssl-dev libkrb5-dev \
        "postgresql-server-dev-$PG_MAJOR=$PG_VERSION"
WORKDIR /src
COPY --from=kb-engine /src/ pg_knowledge_base/
COPY --from=lance-engine /src/ lance_tam/
COPY --from=kb-engine /target/release/libkb_engine.so /engine/
COPY --from=lance-engine /target/release/liblance_engine.so /engine/
RUN set -e; \
    pg_config="/usr/lib/postgresql/$PG_MAJOR/bin/pg_config"; \
    for extension in pg_knowledge_base lance_tam; do \
        make -C "$extension" -j"$(nproc)" PG_CONFIG="$pg_config" with_llvm=no; \
        make -C "$extension" PG_CONFIG="$pg_config" with_llvm=no DESTDIR=/out install install-engine; \
    done

FROM ${BASE_IMAGE}
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        "postgresql-plpython3-$PG_MAJOR=$PG_VERSION" \
        python3-numpy python3-scipy python3-sklearn python3-joblib \
 && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/ /
COPY --from=cluster /cluster/ /
COPY examples/batch_udf/sklearn_train.py examples/batch_udf/sklearn.sql \
     examples/batch_udf/sklearn_buffers.sql examples/batch_udf/check_sklearn.sql \
     /opt/pgvexec/examples/
# Keep BLAS/OpenMP parallelism bounded; callers can override these variables.
ENV OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
RUN python3 -c 'import numpy, scipy, sklearn, joblib; print("ML versions:", numpy.__version__, scipy.__version__, sklearn.__version__, joblib.__version__)' \
 && test -f "$(pg_config --sharedir)/extension/plpython3u.control" \
 && test -f "$(pg_config --sharedir)/extension/pg_knowledge_base.control" \
 && test -f "$(pg_config --pkglibdir)/pg_knowledge_base.so" \
 && test -f "$(pg_config --pkglibdir)/libkb_engine.so" \
 && test -f "$(pg_config --sharedir)/extension/lance_tam.control" \
 && test -f "$(pg_config --pkglibdir)/lance_tam.so" \
 && test -f "$(pg_config --pkglibdir)/liblance_engine.so" \
 && sed -Ei --follow-symlinks "/^shared_preload_libraries[[:space:]]*=/s/'$/,lance_tam'/" \
        "$(pg_config --sharedir)/postgresql.conf.sample"
