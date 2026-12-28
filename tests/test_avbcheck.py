"""Whole-chain AVB check (avb-check): validates top vbmeta, chained vbmeta images, footer
vbmeta blobs, hash and hashtree descriptors, and re-seals what is wrong."""
import os
import shutil
import subprocess
import unittest

from lib import BIN, TESTKEY, have, load, save

AT = "avbtool"


def run(cmd, check=True):
    return subprocess.run(cmd, capture_output=True, text=True, check=check)


class AvbCheckTest(unittest.TestCase):
    def setUp(self):
        if not have(AT, "openssl"):
            self.skipTest("needs avbtool, openssl")
        if not os.path.exists(BIN):
            self.fail("build first: make host")
        import tempfile
        self._td = tempfile.TemporaryDirectory(prefix="twinslot-avb-")
        self.dir = self._td.name
        self.build()

    def tearDown(self):
        self._td.cleanup()

    def p(self, name):
        return os.path.join(self.dir, name)

    def avbtool(self, *args):
        run([AT] + list(args))

    def build(self):
        self.pub = self.p("testkey.avbpubkey")
        self.avbtool("extract_public_key", "--key", TESTKEY, "--output", self.pub)
        save(self.p("vendor_boot_a"), os.urandom(1 << 20))
        self.avbtool("add_hash_footer", "--image", self.p("vendor_boot_a"), "--partition_size", str(16 << 20),
                     "--partition_name", "vendor_boot", "--salt", "13ef4de113ef4de1", "--algorithm", "NONE")
        save(self.p("vendor_a"), os.urandom(2100000))
        self.avbtool("add_hashtree_footer", "--image", self.p("vendor_a"), "--partition_size", str(4 << 20),
                     "--partition_name", "vendor", "--hash_algorithm", "sha1", "--do_not_generate_fec",
                     "--salt", "bd2924e9bd2924e9", "--algorithm", "NONE")
        save(self.p("system_a"), os.urandom(1536 << 10))
        self.avbtool("add_hash_footer", "--image", self.p("system_a"), "--partition_size", str(4 << 20),
                     "--partition_name", "system", "--salt", "2222222222222222", "--key", TESTKEY,
                     "--algorithm", "SHA256_RSA2048")
        self.avbtool("make_vbmeta_image", "--output", self.p("vbmeta_vendor_a"), "--key", TESTKEY,
                     "--algorithm", "SHA256_RSA2048", "--include_descriptors_from_image", self.p("vendor_a"),
                     "--rollback_index", "1")
        self.avbtool("make_vbmeta_image", "--output", self.p("vbmeta_system_a"), "--key", TESTKEY,
                     "--algorithm", "SHA256_RSA2048", "--include_descriptors_from_image", self.p("system_a"),
                     "--rollback_index", "2")
        self.avbtool("make_vbmeta_image", "--output", self.p("vbmeta_a"), "--key", TESTKEY,
                     "--algorithm", "SHA256_RSA2048", "--include_descriptors_from_image",
                     self.p("vendor_boot_a"), "--chain_partition",
                     "vbmeta_vendor:3:" + self.pub, "--chain_partition", "vbmeta_system:2:" + self.pub)

    def avb_check(self, *args):
        return run([BIN, "--dev-dir", self.dir, "avb-check"] + list(args), check=False)

    def avbtool_verify(self):
        """avbtool verify_image over the chain, following chain partitions by their base names."""
        d = os.path.join(self.dir, "verify")
        os.makedirs(d, exist_ok=True)
        for src, dst in (("vbmeta_a", "vbmeta.img"), ("vbmeta_vendor_a", "vbmeta_vendor.img"),
                         ("vbmeta_system_a", "vbmeta_system.img"), ("vendor_a", "vendor.img"),
                         ("system_a", "system.img"), ("vendor_boot_a", "vendor_boot.img"),
                         ("boot_a", "boot.img")):
            if os.path.exists(self.p(src)):
                shutil.copy(self.p(src), os.path.join(d, dst))
        r = run([AT, "verify_image", "--image", os.path.join(d, "vbmeta.img"), "--follow_chain_partitions"],
                check=False)
        shutil.rmtree(d)
        return r

    def test_chain_verifies(self):
        r = self.avb_check("a", "--check")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("hashtree vendor", r.stdout)
        self.assertIn("hash vendor_boot", r.stdout)
        self.assertIn("hash system", r.stdout)
        self.assertEqual(self.avbtool_verify().returncode, 0)

    def test_corrupt_vendor_hashtree_is_resealed(self):
        img = bytearray(load(self.p("vendor_a")))
        img[500000] ^= 0xff
        save(self.p("vendor_a"), bytes(img))
        r = self.avb_check("a", "--check")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("bad vbmeta_vendor_a: hashtree vendor", r.stdout)
        r = self.avb_check("a")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("re-sealed vbmeta_vendor_a", r.stdout)
        self.assertEqual(self.avb_check("a", "--check").returncode, 0)
        self.assertEqual(self.avbtool_verify().returncode, 0)

    def test_flags_are_cleared(self):
        data = bytearray(load(self.p("vbmeta_a")))
        data[120:124] = b"\0\0\0\3"
        save(self.p("vbmeta_a"), bytes(data))
        self.assertNotEqual(self.avb_check("a", "--check").returncode, 0)
        r = self.avb_check("a")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        info = run([AT, "info_image", "--image", self.p("vbmeta_a")]).stdout
        self.assertIn("Flags:                    0", info)
        self.assertEqual(self.avbtool_verify().returncode, 0)

    def test_missing_partition_is_reported(self):
        os.unlink(self.p("system_a"))
        r = self.avb_check("a", "--check")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("bad vbmeta_system_a: hash system: partition not found", r.stdout)
        self.assertNotEqual(self.avb_check("a").returncode, 0)

    def test_rom_signed_boot_footer_is_resigned_and_chain_updated(self):
        key = self.p("romkey.pem")
        pub = self.p("romkey.pub")
        run(["openssl", "genrsa", "-out", key, "2048"])
        self.avbtool("extract_public_key", "--key", key, "--output", pub)
        save(self.p("boot_a"), os.urandom(1 << 20))
        self.avbtool("add_hash_footer", "--image", self.p("boot_a"), "--partition_size", str(8 << 20),
                     "--partition_name", "boot", "--salt", "5a17b0075a17b007", "--key", key,
                     "--algorithm", "SHA256_RSA2048")
        self.avbtool("make_vbmeta_image", "--output", self.p("vbmeta_a"), "--key", TESTKEY,
                     "--algorithm", "SHA256_RSA2048", "--include_descriptors_from_image",
                     self.p("vendor_boot_a"), "--chain_partition", "vbmeta_vendor:3:" + self.pub,
                     "--chain_partition", "vbmeta_system:2:" + self.pub,
                     "--chain_partition", "boot:1:" + pub)
        self.assertEqual(self.avb_check("a", "--check").returncode, 0)
        img = bytearray(load(self.p("boot_a")))
        img[100] ^= 0xff
        save(self.p("boot_a"), bytes(img))
        r = self.avb_check("a")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("re-sealed boot_a", r.stdout)
        self.assertIn("re-sealed vbmeta_a", r.stdout)
        self.assertEqual(self.avb_check("a", "--check").returncode, 0)
        info = run([AT, "info_image", "--image", self.p("vbmeta_a")]).stdout
        self.assertEqual(info.count("cdbb77177f731920bbe0a0f94f84d9038ae0617d"), 4)  # vbmeta + 3 chains
        self.assertEqual(self.avbtool_verify().returncode, 0)

    def test_slot_is_required(self):
        r = run([BIN, "--dev-dir", self.dir, "avb-check"], check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("usage:", r.stderr)
