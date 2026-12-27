FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential ca-certificates cmake git ninja-build && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DEXCH_BUILD_TESTS=OFF \
 && cmake --build build --target exchange_server

FROM ubuntu:24.04
RUN useradd --system --create-home exchange
WORKDIR /app
COPY --from=build /src/build/exchange_server ./
COPY config ./config
COPY web ./web
USER exchange
EXPOSE 5001 8080
# 0.0.0.0 inside the container; publish to loopback on the host (see README).
CMD ["./exchange_server", "--demo", "--host", "0.0.0.0"]
