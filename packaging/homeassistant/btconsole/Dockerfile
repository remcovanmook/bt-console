ARG BUILD_FROM=ghcr.io/home-assistant/base:3.24
FROM ${BUILD_FROM}

# The add-on's version (config.yaml), which is btconsole's release
ARG BUILD_VERSION
ARG CLI_VERSION=6.1.1

# btconsole: the release's static build, out of its self-installer, checked against the release's
# SHA256SUMS. The ha CLI, as Home Assistant's Terminal & SSH has it. bash for root's shell.
RUN set -e; \
    case "$(uname -m)" in \
    aarch64) a=aarch64 cli=aarch64 ;; \
    x86_64) a=x86_64 cli=amd64 ;; \
    *) echo "btconsole: no build for $(uname -m)" >&2; exit 1 ;; \
    esac; \
    u="https://github.com/remcovanmook/bt-console/releases/download/v${BUILD_VERSION:?no version}"; \
    mkdir /tmp/bt; cd /tmp/bt; \
    curl -fsSLO "$u/btconsole-linux-$a.sh"; \
    curl -fsSLO "$u/SHA256SUMS"; \
    grep " btconsole-linux-$a.sh\$" SHA256SUMS | sha256sum -c -; \
    sh "btconsole-linux-$a.sh" --extract x > /dev/null; \
    install -m 0755 x/btconsole /usr/bin/btconsole; \
    curl -fsSL -o /usr/bin/ha "https://github.com/home-assistant/cli/releases/download/$CLI_VERSION/ha_$cli"; \
    chmod a+x /usr/bin/ha; \
    cd /; rm -rf /tmp/bt; \
    sed -i 's|^\(root:.*:\)/bin/[a-z]*sh$|\1/bin/bash|' /etc/passwd

COPY rootfs /
