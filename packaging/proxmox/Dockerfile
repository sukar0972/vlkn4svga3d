# Build environment for the Proxmox VE QEMU package with the vlkn renderer.
# Debian trixie plus the Proxmox repository, which provides
# libproxmox-backup-qemu0-dev and the other pve-qemu build dependencies.
FROM debian:trixie
ARG PVE_QEMU_REF
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git build-essential devscripts equivs \
        pkg-config lintian && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL https://enterprise.proxmox.com/debian/proxmox-archive-keyring-trixie.gpg \
        -o /usr/share/keyrings/proxmox-archive-keyring.gpg \
 && printf '%s\n' 'Types: deb' 'URIs: http://download.proxmox.com/debian/pve' \
        'Suites: trixie' 'Components: pve-no-subscription' \
        'Signed-By: /usr/share/keyrings/proxmox-archive-keyring.gpg' \
        > /etc/apt/sources.list.d/pve.sources
# Install pve-qemu's own build dependencies from its debian/control.
RUN git clone https://git.proxmox.com/git/pve-qemu.git /tmp/pve-qemu \
 && git -C /tmp/pve-qemu checkout "${PVE_QEMU_REF}" \
 && apt-get update \
 && mk-build-deps --install --remove \
        --tool 'apt-get -y --no-install-recommends' /tmp/pve-qemu/debian/control \
 && rm -rf /tmp/pve-qemu /var/lib/apt/lists/*
