# The reference environment: every version is pinned, the compiler included.
# With little memory: docker build --build-arg JOBS=4 .
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
RUN apt-get update && apt-get install -y --no-install-recommends \
      g++-13=13.3.0-6ubuntu2~24.04.2 gcc-13=13.3.0-6ubuntu2~24.04.2 g++ cmake make curl ca-certificates git util-linux \
    && rm -rf /var/lib/apt/lists/*
COPY --from=ghcr.io/astral-sh/uv:0.12.13@sha256:b485bd65cc2cf1c9a93b3554012c9c3778cf7b1b5fd3d3096ce9e1226c97e1e6 /uv /usr/local/bin/
ARG JOBS
WORKDIR /src
COPY scripts/build_deps.sh scripts/
RUN scripts/build_deps.sh release
COPY . .
RUN scripts/ci.sh release
CMD ["build/release/unit_tests"]
