# SPDX-License-Identifier: MIT
# Build stage: compile the native engine, then install Python dependencies.
FROM python:3.11-slim-bookworm AS builder

RUN apt-get update \
    && apt-get install -y --no-install-recommends g++ make \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY Makefile ./
COPY src ./src
RUN make clean && make

COPY requirements.txt ./
RUN python -m venv /opt/venv \
    && /opt/venv/bin/pip install --no-cache-dir -r requirements.txt

# Runtime stage: slim image with the built shared library and the venv.
FROM python:3.11-slim-bookworm

ENV PYTHONUNBUFFERED=1 \
    PYTHONDONTWRITEBYTECODE=1 \
    PHASH_LIB=/app/build/libphash_engine.so \
    PHASH_FIXTURE=/app/data/fixture.json

WORKDIR /app
COPY --from=builder /opt/venv /opt/venv
COPY --from=builder /app/build/libphash_engine.so /app/build/libphash_engine.so
COPY backend ./backend
COPY data ./data
COPY scripts ./scripts

ENV PATH=/opt/venv/bin:$PATH
EXPOSE 8000
HEALTHCHECK --interval=15s --timeout=3s --retries=5 \
    CMD python -c "import urllib.request,sys; \
sys.exit(0 if urllib.request.urlopen('http://127.0.0.1:8000/healthz').status==200 else 1)"

CMD ["uvicorn", "backend.app:app", "--host", "0.0.0.0", "--port", "8000"]
