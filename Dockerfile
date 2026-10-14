# Build stage: compile the server.
FROM ubuntu:24.04 AS build
# hadolint ignore=DL3008
RUN apt-get update \
    && apt-get install -y --no-install-recommends g++ make \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile ./
COPY src ./src
# Link the C++ runtime statically, so the final image needs nothing but libc.
RUN make build/kvserver EXTRA_LDFLAGS="-static-libstdc++ -static-libgcc"

# Runtime stage: only the binary, run as an unprivileged user.
FROM ubuntu:24.04
RUN useradd --system --uid 10001 --no-create-home --shell /usr/sbin/nologin kv
COPY --from=build /src/build/kvserver /usr/local/bin/kvserver
USER 10001
EXPOSE 7878
ENTRYPOINT ["kvserver"]
# Inside a container the server must listen on all interfaces; publish the port with -p.
CMD ["--bind", "0.0.0.0", "--port", "7878"]
