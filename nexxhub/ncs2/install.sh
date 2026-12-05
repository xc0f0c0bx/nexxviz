#!/bin/sh
# Install the field helper for the Neural Compute Stick 2 on the Pi.
# Run on the Pi from this directory:  sh install.sh
# It fetches the last OpenVINO release with support for the stick (2022.3.2),
# builds nexxfieldd against it and installs:
#   /opt/nexx-ncs2/            runtime libraries, helper, network
#   /etc/udev/rules.d/97-myriad-usbboot.rules   USB access for the group users
#   /etc/systemd/system/nexx-field.service
set -eu
cd "$(dirname "$0")"
URL=https://storage.openvinotoolkit.org/repositories/openvino/packages/2022.3.2/linux/l_openvino_toolkit_debian9_2022.3.2.9279.e2c7e4d7b4d_arm64.tgz
SHA=6a02eaf763418e398e1e833462dca2c8e49ebf942a49f5642d93378710c01d51
W=${NCS2_WORK:-$HOME/ncs2-probe}
mkdir -p "$W"
[ -f "$W/ov.tgz" ] || curl -sS -o "$W/ov.tgz" "$URL"
echo "$SHA  $W/ov.tgz" | sha256sum -c -
[ -d "$W/ov" ] || { mkdir "$W/ov" && tar -xzf "$W/ov.tgz" -C "$W/ov" --strip-components=1; }
L="$W/ov/runtime/lib/aarch64"
# beat and downbeat model: "Beat This!" small (CPJKU, MIT licence), ONNX export
BURL=https://huggingface.co/ashudesai/songbird-models/resolve/main/small0.onnx
BSHA=c462b064a4033050ca6a5354bf866ff4610ab1fd8f1dec1e494b20b22d870aea
mkdir -p "$W/models"
[ -f "$W/models/small0.onnx" ] || curl -sSL -o "$W/models/small0.onnx" "$BURL"
echo "$BSHA  $W/models/small0.onnx" | sha256sum -c -
B=$(mktemp -d)
gcc -O2 -Wall -Wextra nexxfieldd.c -I "$W/ov/runtime/include" -L "$L" -lopenvino_c -lopenvino -lm -lpthread -o "$B/nexxfieldd"
# one network per band layer: low, mid, high
python3 make_field_net.py "$B/field0" --seed 7
python3 make_field_net.py "$B/field1" --seed 19
python3 make_field_net.py "$B/field2" --seed 31
sudo install -d /opt/nexx-ncs2/lib
for f in libopenvino.so.2232 libopenvino_c.so.2232 libopenvino_ir_frontend.so.2232 \
         libopenvino_onnx_frontend.so.2232 \
         libopenvino_intel_myriad_plugin.so plugins.xml usb-ma2x8x.mvcmd pcie-ma2x8x.mvcmd; do
    sudo install -m 644 "$L/$f" /opt/nexx-ncs2/lib/
done
sudo install -m 755 "$B/nexxfieldd" /opt/nexx-ncs2/nexxfieldd
sudo rm -f /opt/nexx-ncs2/field.xml /opt/nexx-ncs2/field.bin
sudo install -m 644 "$B"/field[0-2].xml "$B"/field[0-2].bin /opt/nexx-ncs2/
sudo install -m 644 "$W/models/small0.onnx" /opt/nexx-ncs2/beat.onnx
sudo install -m 644 "$W/ov/install_dependencies/97-myriad-usbboot.rules" /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=usb
sudo install -m 644 nexx-field.service /etc/systemd/system/nexx-field.service
sudo systemctl daemon-reload
sudo systemctl enable nexx-field.service
sudo systemctl restart nexx-field.service
rm -rf "$B"
echo "installed; check with: journalctl -u nexx-field -n 5"
