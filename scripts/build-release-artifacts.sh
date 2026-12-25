#!/usr/bin/env bash
set -e

PATH_TO_SBEMU_EXE=${1?param 1 missing - path to SBEMU.EXE}
test -f "$PATH_TO_SBEMU_EXE" || (echo "File $PATH_TO_SBEMU_EXE does not exit"; exit 1)
FULL_PATH_TO_SBEMU_EXE=$(readlink -f "$PATH_TO_SBEMU_EXE")
PATH_TO_RELEASE_NOTES=${2?param 2 missing - path to RELEASE_NOTES.md}
test -f "$PATH_TO_RELEASE_NOTES" || (echo "File $PATH_TO_RELEASE_NOTES does not exit"; exit 1)
FULL_PATH_TO_RELEASE_NOTES=$(readlink -f "$PATH_TO_RELEASE_NOTES")

PATH_TO_OUTPUT_ARTIFACTS=${3?param 3 missing - path to output directory}
test -d "$PATH_TO_OUTPUT_ARTIFACTS" || (echo "Directory $PATH_TO_OUTPUT_ARTIFACTS does not exit"; exit 1)
FULL_PATH_TO_OUTPUT_ARTIFACTS=$(readlink -f "$PATH_TO_OUTPUT_ARTIFACTS")

mkdir -p /tmp/sbemu_usb_img
rm -rf /tmp/sbemu_usb_img/*
pushd /tmp/sbemu_usb_img
wget https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/distributions/1.4/FD14-LiteUSB.zip
wget https://www.freedos.org/download/verify.txt
grep -q "857dcd2ebf9d3d094320154db5fb5b830acba6fb98f981a95a0ca7ab3350338b  FD14-LiteUSB.zip" verify.txt
echo "857dcd2ebf9d3d094320154db5fb5b830acba6fb98f981a95a0ca7ab3350338b  FD14-LiteUSB.zip" | shasum -a 256 --check
unzip FD14-LiteUSB.zip
rm FD14-LiteUSB.zip
# the 32 MB filesystem can't just be stretched:
# make a new 240 MB volume instead (should fit all "256 MB" drives)
# keep the original image's geometry (16 heads, 63 sectors)
truncate -s $((465*16*63*512)) tmp.img
dd if=FD14LITE.img of=tmp.img bs=446 count=1 conv=notrunc
echo 'start=63, type=6, bootable' | sfdisk tmp.img
mkfs.fat -F 16 -g 16/63 -h 63 -n FD14-LITE --offset 63 tmp.img
# sfdisk assumes 255 heads, so fix the partition's end CHS (464/15/63)
printf '\x0f\x7f\xd0' | dd of=tmp.img bs=1 seek=451 conv=notrunc
# FreeDOS boot code, keeping the new BPB (bytes 11-61)
dd if=FD14LITE.img of=tmp.img bs=1 skip=$((63*512)) seek=$((63*512)) count=11 conv=notrunc
dd if=FD14LITE.img of=tmp.img bs=1 skip=$((63*512+62)) seek=$((63*512+62)) count=450 conv=notrunc
mkdir freedos_files
mcopy -s -m -i FD14LITE.img@@$((63*512)) '::*' freedos_files
mcopy -s -m -i tmp.img@@$((63*512)) freedos_files/* ::
rm -r freedos_files
mv tmp.img FD14LITE.img
wget https://github.com/Baron-von-Riedesel/Jemm/releases/download/v5.84/JemmB_v584.zip
echo "80bee162c9574066112a3204af6f72666428f7c139836f4418d92aae7bfb5056  JemmB_v584.zip" | shasum -a 256 --check
wget https://github.com/crazii/HX/releases/download/v0.1-beta4fix2/HDPMI32i.zip
echo "69a559f02a954afa2550bf8840adfaa27dad7eeeab93a12b2642c283bf3d5bcb  HDPMI32i.zip" | shasum -a 256 --check
wget https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/repositories/1.3/base/ctmouse.zip
echo "a891124cd5b13e8141778fcae718f3b2667b0a49727ce92b782ab11a8c4bb63a  ctmouse.zip" | shasum -a 256 --check
mkdir -p /tmp/SBEMU
mkdir -p /tmp/mnt
sudo mount FD14LITE.img /tmp/mnt -t vfat -o loop,offset=$((63*512)),rw,uid="$(id -u)",gid="$(id -g)"
mkdir /tmp/mnt/sbemu
cp "$FULL_PATH_TO_SBEMU_EXE" /tmp/mnt/sbemu
cp "$FULL_PATH_TO_RELEASE_NOTES" /tmp/mnt/sbemu
cp "$FULL_PATH_TO_SBEMU_EXE" /tmp/SBEMU
cp "$FULL_PATH_TO_RELEASE_NOTES" /tmp/SBEMU
cp "$FULL_PATH_TO_OUTPUT_ARTIFACTS/src/README.txt" /tmp/SBEMU #hack end user readme. don't want to touch the yml
cp "$FULL_PATH_TO_OUTPUT_ARTIFACTS/src/README.txt" /tmp/mnt/sbemu
pushd /tmp/mnt
mkdir jemm
cd jemm
unzip /tmp/sbemu_usb_img/JemmB_v584.zip
cp JEMMEX.EXE /tmp/SBEMU
cp JLOAD.EXE /tmp/SBEMU
cp QPIEMU.DLL /tmp/SBEMU
cd ..
mkdir hdpmi
cd hdpmi
unzip /tmp/sbemu_usb_img/HDPMI32i.zip
cp HDPMI32i.EXE /tmp/SBEMU
cd ..
mkdir ctmouse
unzip -j "/tmp/sbemu_usb_img/ctmouse.zip" "BIN/CTMOUSE.EXE" -d "ctmouse"
sed -i 's/DEVICE=\\FREEDOS\\BIN\\HIMEMX.EXE/DEVICE=\\JEMM\\JEMMEX.EXE MAXEXT=2097152\nDEVICE=\\JEMM\\JLOAD.EXE \\JEMM\\QPIEMU.DLL/g' fdconfig.sys
mv setup.bat setup.bak
echo 'LH \HDPMI\HDPMI32I.EXE' > setup.bat
echo 'LH \SBEMU\SBEMU.EXE' >> setup.bat
echo 'LH \CTMOUSE\CTMOUSE.EXE' >> setup.bat
popd
rm JemmB_v584.zip
rm HDPMI32i.zip
rm ctmouse.zip
sudo umount /tmp/mnt
pushd /tmp
zip -9 SBEMU.zip SBEMU/*
mv SBEMU.zip "$FULL_PATH_TO_OUTPUT_ARTIFACTS"
ls -lh SBEMU
rm -rf SBEMU
popd
mv FD14LITE.img SBEMU-FD14-USB.img
xz -k -9e SBEMU-FD14-USB.img
mv SBEMU-FD14-USB.img.xz "$FULL_PATH_TO_OUTPUT_ARTIFACTS"
popd
rm -rf /tmp/sbemu_usb_img
rm -rf /tmp/mnt
