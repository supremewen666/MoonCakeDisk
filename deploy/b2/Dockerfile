# 仅发送白名单上下文。在镜像中重新编译 Linux ELF，不能复制 macOS 的 Mach-O。
FROM debian:trixie-slim AS build
ARG JOBS=2
ARG RELEASE_FLAGS="-O3 -DNDEBUG"
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential git cmake ca-certificates libpq-dev libcurl4-openssl-dev \
    libssl-dev uuid-dev zlib1g-dev libjsoncpp-dev && rm -rf /var/lib/apt/lists/*
# 使用和原生验收相同版本的 Drogon 与其配套 Trantor，下载依赖的层可跨业务修改复用。
RUN git clone --branch v1.9.14 --depth 1 --recurse-submodules --shallow-submodules \
    https://github.com/drogonframework/drogon.git /drogon \
    && cmake -S /drogon -B /deps -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_FLAGS_RELEASE=$RELEASE_FLAGS" -DBUILD_SHARED_LIBS=OFF \
       -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF -DBUILD_TESTING=OFF \
    && cmake --build /deps --parallel "$JOBS" && cmake --install /deps
WORKDIR /src
COPY CMakeLists.txt .
COPY sql sql
COPY src src
RUN cmake -S . -B /out -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_FLAGS_RELEASE=$RELEASE_FLAGS" -DBUILD_TESTING=OFF \
    && cmake --build /out --target mooncakedisk --parallel "$JOBS"

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates curl libjsoncpp26 libuuid1 libpq5 && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/mooncakedisk /usr/local/bin/mooncakedisk
RUN ldd /usr/local/bin/mooncakedisk > /tmp/libs && ! grep -q 'not found' /tmp/libs
USER 65532:65532
WORKDIR /tmp
ENTRYPOINT ["/usr/local/bin/mooncakedisk"]
