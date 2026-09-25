# Build and run a Strata storage cell.
#
#   docker build -t strata -f deploy/Dockerfile .
#   docker run --rm -p 7010:7010 -v strata-c0:/data strata
FROM ubuntu:24.04 AS build

RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ make openjdk-21-jdk-headless ca-certificates \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .
# Tests run in the image build: a cell that cannot pass its own suite should not
# become an artifact someone deploys.
RUN make -j"$(nproc)" all java && make test

FROM ubuntu:24.04 AS runtime

RUN apt-get update \
 && apt-get install -y --no-install-recommends libstdc++6 openjdk-21-jre-headless \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --create-home strata

COPY --from=build /src/build/cellsrv   /usr/local/bin/cellsrv
COPY --from=build /src/build/stratactl /usr/local/bin/stratactl
COPY --from=build /src/build/java      /opt/strata/java
COPY --from=build /src/scripts         /opt/strata/scripts

RUN mkdir -p /data && chown strata:strata /data
USER strata
VOLUME /data
EXPOSE 7010

ENV STRATA_CELL_ID=cell-0 \
    STRATA_PORT=7010 \
    STRATA_DRAM_CACHE_MB=64 \
    STRATA_FLASH_CACHE_MB=512 \
    STRATA_LOG_LEVEL=info

ENTRYPOINT ["/bin/sh", "-c", "exec cellsrv \
  --data-dir /data \
  --id \"$STRATA_CELL_ID\" \
  --port \"$STRATA_PORT\" \
  --dram-cache-mb \"$STRATA_DRAM_CACHE_MB\" \
  --flash-cache-mb \"$STRATA_FLASH_CACHE_MB\" \
  --log-level \"$STRATA_LOG_LEVEL\""]
