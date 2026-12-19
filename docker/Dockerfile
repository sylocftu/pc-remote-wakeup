# Pinned PlatformIO toolchain for reproducible builds/flashes of the
# ESP32-S3 firmware. See compose.yaml for usage.
#
# The platform, toolchain and libraries from platformio.ini are installed
# at image build time, so a `docker compose run --rm build` works offline
# and can't drift with upstream PlatformIO updates. include/secrets.h is
# never copied in -- it arrives through the /work bind mount at run time.

FROM python:3.12-slim

ARG PLATFORMIO_VERSION=6.2.0
# Match the host user that owns the bind-mounted repo (see compose.yaml).
ARG UID=1001
ARG GID=1001

RUN apt-get update \
 && apt-get install -y --no-install-recommends git \
 && rm -rf /var/lib/apt/lists/* \
 && pip install --no-cache-dir "platformio==${PLATFORMIO_VERSION}"

# Non-root user in dialout so it can open /dev/ttyACM* for flashing.
# /work/.pio is pre-created so the named build volume inherits its owner.
RUN groupadd -g ${GID} builder \
 && useradd -m -u ${UID} -g ${GID} -G dialout builder \
 && mkdir -p /work/.pio && chown -R builder:builder /work
USER builder

WORKDIR /tmp/prefetch
COPY --chown=builder:builder platformio.ini .
RUN pio pkg install

WORKDIR /work
