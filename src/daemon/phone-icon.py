"""Fetch only the requested app from the matching trusted USB iPhone."""
import ctypes as c
import os
import pathlib
import plistlib
import subprocess
import sys
import tempfile

device, bundle, prefix = sys.argv[1:]
if not bundle or len(bundle)>255 or not all(ch.isalnum() or ch in ".-_" for ch in bundle):
    sys.exit(1)
def read(*cmd):
    return subprocess.check_output(cmd, timeout=3, text=True).strip()

udid = next((u for u in read("idevice_id", "-l").splitlines()
             if read("ideviceinfo", "-u", u, "-k", "BluetoothAddress").upper().replace(":", "_")
             == device.split("dev_")[-1].upper()), None)
if not udid:
    sys.exit(1)
lib = c.CDLL("libimobiledevice-1.0.so.6")
plist = c.CDLL("libplist-2.0.so.4")
phone, spring, proxy, result, data = (c.c_void_p() for _ in range(5))
length = c.c_uint64()
if lib.idevice_new(c.byref(phone), udid.encode()):
    sys.exit(1)
def save(ext, payload):
    path = pathlib.Path(prefix + ext)
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.NamedTemporaryFile(dir=path.parent,delete=False) as f:
        f.write(payload)
    os.replace(f.name,path)

app = bundle.encode()
if not lib.sbservices_client_start_service(phone,c.byref(spring),b"EVlink"):
    if not lib.sbservices_get_icon_pngdata(spring,app,c.byref(data),c.byref(length)) and 0 < length.value < 4000000:
        save(".png",c.string_at(data,length.value))
    lib.sbservices_client_free(spring)
if not lib.instproxy_client_start_service(phone,c.byref(proxy),b"EVlink"):
    apps = (c.c_char_p * 2)(app,None)
    if not lib.instproxy_lookup(proxy,apps,None,c.byref(result)) and result:
        xml, size = c.c_void_p(), c.c_uint32()
        plist.plist_to_xml(result,c.byref(xml),c.byref(size))
        item = plistlib.loads(c.string_at(xml,size.value)).get(bundle,{})
        name = item.get("CFBundleDisplayName") or item.get("CFBundleName")
        if name and name != bundle:
            save(".name",name.strip().encode())
    lib.instproxy_client_free(proxy)
lib.idevice_free(phone)
