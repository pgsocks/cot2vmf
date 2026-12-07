ARG DEBIAN_IMAGE=debian:trixie-slim@sha256:f6b08b09a05725f9431502d3b5714f5c4576e82c1a84fa1debe0c24a7e0c3ec4
FROM ${DEBIAN_IMAGE} AS build
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates cmake g++ git make perl \
    && rm -rf /var/lib/apt/lists/*

ARG SP_BUILD_WEB=ON
WORKDIR /source
COPY CMakeLists.txt CMakePresets.json ./
COPY cmake/ ./cmake/
RUN cmake --preset docker-dependencies -DSP_BUILD_WEB="${SP_BUILD_WEB}" \
        -DCMAKE_INSTALL_LIBDIR=lib \
    && cmake --build --preset docker-dependencies --parallel 4

COPY include/ ./include/
COPY src/ ./src/
RUN cmake --preset no-tests -DSP_BUILD_WEB="${SP_BUILD_WEB}" \
    && cmake --build --preset no-tests --parallel 4 \
    && cmake --install build/no-tests --prefix /stage

FROM ${DEBIAN_IMAGE} AS runtime
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates libstdc++6 \
    && rm -rf /var/lib/apt/lists/* \
    && install -d -o 10001 -g 10001 /workspace

COPY --from=build /stage/bin/ /usr/local/bin/
COPY --from=build /stage/lib/stream-pipeline/ /usr/local/lib/stream-pipeline/

WORKDIR /workspace
COPY --chown=10001:10001 examples/ ./examples/
USER 10001:10001

# The editor binds to loopback. Use Linux host networking to reach it.
ENTRYPOINT ["/usr/local/bin/stream-pipeline"]
CMD ["catalog"]
