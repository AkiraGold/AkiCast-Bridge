# Build AkiCast Bridge for Linux (host network + /dev/snd at runtime).
FROM debian:bookworm-slim AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake pkg-config \
    libssl-dev libasound2-dev ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
# Expect build context to include sibling lib as "lib/"
COPY lib/ /src/lib/
COPY . /src/bridge/

WORKDIR /src/bridge
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DAKICAST_LIB_DIR=/src/lib \
    && cmake --build build -j \
    && cp build/akicast_bridge /usr/local/bin/akicast_bridge

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    libssl3 libasound2 ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /usr/local/bin/akicast_bridge /usr/local/bin/akicast_bridge
RUN mkdir -p /var/lib/akicast-bridge
ENV AKICAST_BRIDGE_PORT=7411
VOLUME ["/var/lib/akicast-bridge"]
EXPOSE 7411/tcp
ENTRYPOINT ["/usr/local/bin/akicast_bridge", "--data-dir", "/var/lib/akicast-bridge"]
