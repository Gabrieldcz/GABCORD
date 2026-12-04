#!/usr/bin/env bash
set -euo pipefail

# Instalador do servidor Linux dedicado 24/7 do GABCORD (Oracle Cloud Ubuntu ARM64 / x86_64)
PORT="${GABCORD_PORT:-47890}"
SERVER_NAME="${GABCORD_NAME:-GABCORD Squad}"
DATA_DIR="${GABCORD_DATA_DIR:-/var/lib/gabcord}"
SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

echo "=== [1/6] Instalando dependencias de build (g++, cmake, OpenSSL, libcurl, nlohmann-json) ==="
sudo apt-get update -y
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
    build-essential cmake pkg-config libssl-dev libcurl4-openssl-dev nlohmann-json3-dev curl

echo "=== [2/6] Compilando gabcord_server nativo (Release -O3) ==="
BUILD_DIR="${SRC_DIR}/build-linux"
rm -rf "${BUILD_DIR}"
cmake -S "${SRC_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" --target gabcord_server -j"$(nproc)"

echo "=== [3/6] Instalando binario e diretorio de dados 24/7 ==="
sudo install -m 0755 "${BUILD_DIR}/gabcord_server" /usr/local/bin/gabcord_server
sudo mkdir -p "${DATA_DIR}"
if ! id -u gabcord >/dev/null 2>&1; then
    sudo useradd --system --home "${DATA_DIR}" --shell /usr/sbin/nologin gabcord
fi
sudo chown -R gabcord:gabcord "${DATA_DIR}"

echo "=== [4/6] Otimizando buffers UDP do kernel Linux para voz e 4K120 ==="
sudo tee /etc/sysctl.d/99-gabcord-udp.conf >/dev/null <<'EOF'
net.core.rmem_max=16777216
net.core.wmem_max=16777216
net.core.rmem_default=4194304
net.core.wmem_default=4194304
net.core.netdev_max_backlog=16384
EOF
sudo sysctl --system >/dev/null || true

echo "=== [5/6] Abrindo porta TCP+UDP ${PORT} no firewall da VM (iptables + ufw) ==="
if command -v iptables >/dev/null 2>&1; then
    sudo iptables -C INPUT -p tcp --dport "${PORT}" -j ACCEPT 2>/dev/null || sudo iptables -I INPUT 1 -p tcp --dport "${PORT}" -j ACCEPT
    sudo iptables -C INPUT -p udp --dport "${PORT}" -j ACCEPT 2>/dev/null || sudo iptables -I INPUT 1 -p udp --dport "${PORT}" -j ACCEPT
    if command -v netfilter-persistent >/dev/null 2>&1; then
        sudo netfilter-persistent save || true
    elif [ -d /etc/iptables ]; then
        sudo sh -c 'iptables-save > /etc/iptables/rules.v4' || true
    fi
fi
if command -v ufw >/dev/null 2>&1 && sudo ufw status | grep -q "Status: active"; then
    sudo ufw allow "${PORT}/tcp" || true
    sudo ufw allow "${PORT}/udp" || true
fi

PUBLIC_IP="${GABCORD_PUBLIC_IP:-$(curl -4 -fsS --max-time 5 https://api.ipify.org || true)}"
EXTRA_ARGS=""
if [ -n "${PUBLIC_IP}" ]; then
    EXTRA_ARGS="--public-ip ${PUBLIC_IP}"
fi

echo "=== [6/6] Instalando e iniciando servico systemd 24/7 (gabcord-server) ==="
sudo tee /etc/systemd/system/gabcord-server.service >/dev/null <<EOF
[Unit]
Description=GABCORD 24/7 Dedicated Voice, Chat & 4K120 SFU Server
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=gabcord
Group=gabcord
Environment=GABCORD_DATA_DIR=${DATA_DIR}
ExecStart=/usr/local/bin/gabcord_server --port ${PORT} --state ${DATA_DIR}/server_state.json --name "${SERVER_NAME}" ${EXTRA_ARGS}
Restart=always
RestartSec=2
LimitNOFILE=65536
Nice=-5

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable --now gabcord-server.service
sleep 2
echo ""
echo "=== Status do servico ==="
sudo systemctl --no-pager --full status gabcord-server.service | head -n 20 || true
echo ""
echo "=== Logs iniciais e Link de Convite ==="
sudo journalctl -u gabcord-server.service -n 20 --no-pager || true
