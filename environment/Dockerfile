FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates clang-format cmake g++ git ninja-build python3 \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY src/ /app/

RUN git init -q \
 && git config user.name "Tideline Task" \
 && git config user.email "task@tideline.invalid" \
 && git add -A \
 && GIT_AUTHOR_DATE="2026-12-20T00:00:00Z" GIT_COMMITTER_DATE="2026-12-20T00:00:00Z" \
    git commit -qm "Tideline baseline" \
 && cp -a /app /opt/tideline-baseline

RUN cmake -S /app -B /tmp/baseline-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build /tmp/baseline-build -j 4 \
 && rm -rf /tmp/baseline-build
