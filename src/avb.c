#include "avb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootimg.h"
#include "hash.h"
#include "testkey.h"

/* libavb's on-disk format, all big-endian. */
#define HEADER_SIZE 256
#define MAX_BLOB (1u << 20)
#define FLAGS_OFF 120
#define FLAG_HASHTREE_DISABLED 1u
#define FLAG_VERIFICATION_DISABLED 2u
#define ALG_SHA256_RSA2048 1u

#define TAG_HASHTREE 1
#define TAG_HASH 2
#define TAG_CHAIN 4
#define HASHTREE_FIXED 164 /* after the 16-byte tag/length */
#define HASH_FIXED 116
#define CHAIN_FIXED 76

#define KEY_BYTES 256
#define LIMBS (KEY_BYTES / 4)
#define MAX_LIMBS 256 /* RSA-8192 */
#define MAX_KEY_BYTES 1024

static void put_be64(void *p, u64 v)
{
	put_be32(p, (u32)(v >> 32));
	put_be32((u8 *)p + 4, (u32)v);
}

/* ---- AVB footers ---- */

int avb_footer_read(const struct part *p, struct avb_footer *f)
{
	u8 raw[AVB_FOOTER_SIZE];
	if (p->size < 2 * AVB_FOOTER_SIZE || part_read(p, raw, sizeof(raw), p->size - AVB_FOOTER_SIZE) ||
	    memcmp(raw, "AVBf", 4) || get_be32(raw + 4) != 1)
		return EXIT_BAD_INPUT;
	f->original_size = get_be64(raw + 12);
	f->vbmeta_offset = get_be64(raw + 20);
	f->vbmeta_size = get_be64(raw + 28);
	if (f->original_size > f->vbmeta_offset || f->vbmeta_size < HEADER_SIZE || f->vbmeta_size > MAX_BLOB ||
	    f->vbmeta_offset > p->size - AVB_FOOTER_SIZE ||
	    f->vbmeta_size > p->size - AVB_FOOTER_SIZE - f->vbmeta_offset)
		return EXIT_BAD_INPUT;
	return EXIT_OK;
}

void avb_footer_encode(const struct avb_footer *f, u8 out[AVB_FOOTER_SIZE])
{
	memset(out, 0, AVB_FOOTER_SIZE);
	memcpy(out, "AVBf", 4);
	put_be32(out + 4, 1);
	put_be32(out + 8, 0);
	put_be64(out + 12, f->original_size);
	put_be64(out + 20, f->vbmeta_offset);
	put_be64(out + 28, f->vbmeta_size);
}

/* ---- RSA-2048 PKCS#1 v1.5 signing with the test key ---- */

static void limbs_from_be(u32 *l, const u8 *be, int n)
{
	for (int i = 0; i < n; i++)
		l[i] = get_be32(be + 4 * (n - 1 - i));
}

static void limbs_to_be(u8 *be, const u32 *l, int n)
{
	for (int i = 0; i < n; i++)
		put_be32(be + 4 * (n - 1 - i), l[i]);
}

/* r = a * b / 2^2048 mod n (Montgomery, CIOS); n0inv = -1/n mod 2^32. */
static void mont_mul(u32 *r, const u32 *a, const u32 *b, const u32 *n, u32 n0inv, int limbs)
{
	u32 t[MAX_LIMBS + 2];
	memset(t, 0, (size_t)(limbs + 2) * sizeof(u32));
	for (int i = 0; i < limbs; i++) {
		u64 c = 0;
		for (int j = 0; j < limbs; j++) {
			c += (u64)t[j] + (u64)a[j] * b[i];
			t[j] = (u32)c;
			c >>= 32;
		}
		c += t[limbs];
		t[limbs] = (u32)c;
		t[limbs + 1] = (u32)(c >> 32);

		u32 m = t[0] * n0inv;
		c = ((u64)t[0] + (u64)m * n[0]) >> 32;
		for (int j = 1; j < limbs; j++) {
			c += (u64)t[j] + (u64)m * n[j];
			t[j - 1] = (u32)c;
			c >>= 32;
		}
		c += t[limbs];
		t[limbs - 1] = (u32)c;
		t[limbs] = t[limbs + 1] + (u32)(c >> 32);
	}
	bool ge = t[limbs] != 0;
	if (!ge) {
		ge = true;
		for (int i = limbs - 1; i >= 0; i--)
			if (t[i] != n[i]) {
				ge = t[i] > n[i];
				break;
			}
	}
	if (ge) {
		u64 borrow = 0;
		for (int i = 0; i < limbs; i++) {
			u64 d = (u64)t[i] - n[i] - borrow;
			t[i] = (u32)d;
			borrow = (d >> 32) & 1;
		}
	}
	memcpy(r, t, (size_t)limbs * 4);
}

static void rsa_sign(const u8 digest[32], u8 sig[KEY_BYTES])
{
	static const u8 sha256_info[] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
					 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
	u8 em[KEY_BYTES];
	size_t ps = KEY_BYTES - 3 - sizeof(sha256_info) - 32;
	em[0] = 0;
	em[1] = 1;
	memset(em + 2, 0xff, ps);
	em[2 + ps] = 0;
	memcpy(em + 3 + ps, sha256_info, sizeof(sha256_info));
	memcpy(em + KEY_BYTES - 32, digest, 32);

	u32 n[LIMBS], rr[LIMBS], m[LIMBS], one[LIMBS] = {1}, x[LIMBS], am[LIMBS];
	u32 n0inv = get_be32(testkey_avb_public + 4);
	limbs_from_be(n, testkey_avb_public + 8, LIMBS);
	limbs_from_be(rr, testkey_avb_public + 8 + KEY_BYTES, LIMBS);
	limbs_from_be(m, em, LIMBS);
	mont_mul(am, m, rr, n, n0inv, LIMBS);  /* m in Montgomery form */
	mont_mul(x, one, rr, n, n0inv, LIMBS); /* 1 in Montgomery form */
	for (int i = 0; i < KEY_BYTES * 8; i++) {
		mont_mul(x, x, x, n, n0inv, LIMBS);
		if (testkey_d[i / 8] & (0x80 >> (i % 8)))
			mont_mul(x, x, am, n, n0inv, LIMBS);
	}
	mont_mul(x, x, one, n, n0inv, LIMBS);
	limbs_to_be(sig, x, LIMBS);
}

/* ---- the images vbmeta describes ---- */

static void salted_sha256(const u8 *salt, u32 salt_len, const u8 *data, size_t n, u8 out[32])
{
	struct sha256 s;
	sha256_init(&s);
	sha256_update(&s, salt, salt_len);
	sha256_update(&s, data, n);
	sha256_final(&s, out);
}

/* avbtool's default hashtree hash; out gets 20 bytes. */
static void salted_sha1(const u8 *salt, u32 salt_len, const u8 *data, size_t n, u8 *out)
{
	struct sha1 s;
	sha1_init(&s);
	sha1_update(&s, salt, salt_len);
	sha1_update(&s, data, n);
	sha1_final(&s, out);
}

static void salted_digest(bool sha1, const u8 *salt, u32 salt_len, const u8 *data, size_t n, u8 *out)
{
	if (sha1)
		salted_sha1(salt, salt_len, data, n, out);
	else
		salted_sha256(salt, salt_len, data, n, out);
}

static int image_digest(const struct part *p, u64 size, const u8 *salt, u32 salt_len, u8 out[32])
{
	enum { CHUNK = 4 << 20 };
	if (size > p->size)
		return EXIT_BAD_INPUT;
	u8 *buf = xmalloc(CHUNK);
	struct sha256 s;
	sha256_init(&s);
	sha256_update(&s, salt, salt_len);
	int r = EXIT_OK;
	for (u64 off = 0; off < size && !r; off += CHUNK) {
		size_t n = (size_t)MIN((u64)CHUNK, size - off);
		if (!(r = part_read(p, buf, n, off)))
			sha256_update(&s, buf, n);
	}
	free(buf);
	if (!r)
		sha256_final(&s, out);
	return r;
}

/*
 * dm-verity tree as avbtool builds it: level 0 hashes the data blocks, each
 * level is padded to a whole block, the top level is stored first, and the
 * root is the hash of the top level. Every entry takes 32 bytes: a SHA-1
 * digest is zero-padded to the next power of two, as avbtool does.
 */
static int hashtree(const struct part *p, u64 image_size, u32 bs, bool sha1, const u8 *salt, u32 salt_len,
		    u8 **tree_out, u64 *tree_size, u8 root[32])
{
	enum { MAX_LEVELS = 16, CHUNK = 4 << 20 };
	u64 sizes[MAX_LEVELS], offsets[MAX_LEVELS], total = 0;
	int levels = 0;
	/* Whole blocks per chunk, so the zero padding of the last one stays inside buf. */
	if (bs < 512 || bs > CHUNK || bs & (bs - 1))
		return EXIT_BAD_INPUT;
	for (u64 size = image_size; size > bs; levels++) {
		if (levels == MAX_LEVELS)
			return EXIT_BAD_INPUT;
		size = ALIGN_UP((size + bs - 1) / bs * 32, bs);
		sizes[levels] = size;
		total += size;
	}
	if (!levels || image_size > p->size)
		return EXIT_BAD_INPUT;
	for (int l = 0; l < levels; l++) {
		offsets[l] = 0;
		for (int k = l + 1; k < levels; k++)
			offsets[l] += sizes[k];
	}

	u8 *tree = xcalloc(1, (size_t)total);
	u8 *buf = xmalloc(CHUNK);
	int r = EXIT_OK;
	u64 block = 0;
	for (u64 off = 0; off < image_size && !r; off += CHUNK) {
		size_t n = (size_t)MIN((u64)CHUNK, image_size - off);
		if ((r = part_read(p, buf, n, off)))
			break;
		if (n % bs) /* a short last block hashes as if zero-padded */
			memset(buf + n, 0, bs - n % bs);
		for (size_t i = 0; i < n; i += bs, block++)
			salted_digest(sha1, salt, salt_len, buf + i, bs, tree + offsets[0] + block * 32);
		progress((unsigned)(off * 1000 / image_size), "hashing %s", p->name);
	}
	free(buf);
	for (int l = 1; l < levels && !r; l++)
		for (u64 i = 0; i < sizes[l - 1] / bs; i++)
			salted_digest(sha1, salt, salt_len, tree + offsets[l - 1] + i * bs, bs, tree + offsets[l] + i * 32);
	if (r) {
		free(tree);
		return r;
	}
	salted_digest(sha1, salt, salt_len, tree + offsets[levels - 1], bs, root);
	*tree_out = tree;
	*tree_size = total;
	return EXIT_OK;
}

/* ---- vbmeta structs ---- */

struct vbmeta {
	struct part part;
	u64 offset; /* of the blob in the partition: 0, or where an AVB footer points */
	bool in_footer;
	struct avb_footer footer;
	u8 *blob;
	size_t len;
	u8 *desc; /* rebuilt descriptors */
	size_t desc_len;
};

struct reseal {
	int slot;
	const struct part *ramdisk, *vendor; /* the edited images */
	const char *ramdisk_name;            /* "vendor_boot" or "boot" */
	int changed;
	bool saw_ramdisk, saw_vendor;
	bool ramdisk_footer_done, ramdisk_footer_resigned;
	bool vendor_footer_done, vendor_footer_resigned;
};

/* The blob at v->offset, within room bytes; the caller has opened v->part. */
static int vbmeta_load_blob(struct vbmeta *v, u64 room)
{
	u8 h[HEADER_SIZE];
	if (room < HEADER_SIZE)
		return EXIT_BAD_INPUT;
	int r = part_read(&v->part, h, sizeof(h), v->offset);
	if (r)
		return r;
	u64 auth = get_be64(h + 12), aux = get_be64(h + 20);
	if (memcmp(h, "AVB0", 4) || auth > MAX_BLOB || aux > MAX_BLOB || HEADER_SIZE + auth + aux > room) {
		msg("%s holds no vbmeta image", v->part.name);
		return EXIT_BAD_INPUT;
	}
	v->len = (size_t)(HEADER_SIZE + auth + aux);
	v->blob = xmalloc(v->len);
	if ((r = part_read(&v->part, v->blob, v->len, v->offset)))
		return r;
	u64 doff = get_be64(h + 96), dsize = get_be64(h + 104);
	if (doff > aux || dsize > aux - doff) {
		msg("%s: descriptors out of range", v->part.name);
		return EXIT_BAD_INPUT;
	}
	return EXIT_OK;
}

static int vbmeta_load(struct vbmeta *v, const char *name, bool write)
{
	memset(v, 0, sizeof(*v));
	int r = part_open(&v->part, name, write);
	return r ? r : vbmeta_load_blob(v, v->part.size);
}

/* The vbmeta an image's AVB footer points at; EXIT_BAD_INPUT if it has none. p stays the caller's. */
static int vbmeta_load_footer(struct vbmeta *v, const struct part *p)
{
	memset(v, 0, sizeof(*v));
	v->part = *p;
	v->part.own_fd = false;
	if (avb_footer_read(p, &v->footer))
		return EXIT_BAD_INPUT;
	v->in_footer = true;
	v->offset = v->footer.vbmeta_offset;
	return vbmeta_load_blob(v, p->size - AVB_FOOTER_SIZE - v->offset);
}

static void vbmeta_free(struct vbmeta *v)
{
	free(v->blob);
	free(v->desc);
	part_close(&v->part);
}

static void desc_append(struct vbmeta *v, const u8 *d, size_t n)
{
	v->desc = xrealloc(v->desc, v->desc_len + n);
	memcpy(v->desc + v->desc_len, d, n);
	v->desc_len += n;
}

/*
 * Writes v with its rebuilt descriptors. vbmeta partitions and signed footer
 * blobs (which a chain verifies) are signed with the test key; an unsigned
 * footer blob (algorithm NONE: its descriptors are only copied into vbmeta at
 * build time) stays unsigned.
 */
static int vbmeta_sign_write(struct vbmeta *v)
{
	const u8 *h = v->blob;
	const u8 *aux_old = v->blob + HEADER_SIZE + get_be64(h + 12);
	u32 old_alg = get_be32(h + 28);
	bool sign = old_alg != 0 || !v->in_footer;
	u64 md_size = sign ? get_be64(h + 88) : 0;
	const u8 *md = aux_old + get_be64(h + 80);
	if (get_be64(h + 80) > get_be64(h + 20) || md_size > get_be64(h + 20) - get_be64(h + 80))
		md_size = 0;
	u64 old_ko = get_be64(h + 64), old_kl = get_be64(h + 72);
	if (old_alg && old_ko <= get_be64(h + 20) && old_kl <= get_be64(h + 20) - old_ko &&
	    (old_kl != sizeof(testkey_avb_public) || memcmp(aux_old + old_ko, testkey_avb_public, old_kl)))
		msg("note: %s was signed with another key; it is now signed with the AOSP test key, which an "
		    "unlocked bootloader accepts and a locked one may refuse", v->part.name);
	size_t key_len = sign ? sizeof(testkey_avb_public) : 0;
	size_t aux_len = ALIGN_UP(v->desc_len + key_len + md_size, 64);
	size_t auth_len = sign ? ALIGN_UP(32 + KEY_BYTES, 64) : 0;
	size_t len = HEADER_SIZE + auth_len + aux_len;
	u64 room = v->in_footer ? v->part.size - AVB_FOOTER_SIZE - v->offset : v->part.size;
	if (len > room) {
		msg("%s is too small for the re-signed vbmeta", v->part.name);
		return EXIT_BAD_INPUT;
	}

	u8 *out = xcalloc(1, MAX(len, v->len));
	memcpy(out, h, HEADER_SIZE);
	put_be64(out + 12, auth_len);
	put_be64(out + 20, aux_len);
	put_be32(out + 28, sign ? ALG_SHA256_RSA2048 : 0);
	put_be64(out + 32, 0); /* hash */
	put_be64(out + 40, sign ? 32 : 0);
	put_be64(out + 48, sign ? 32 : 0); /* signature */
	put_be64(out + 56, sign ? KEY_BYTES : 0);
	put_be64(out + 64, v->desc_len); /* public key */
	put_be64(out + 72, key_len);
	put_be64(out + 80, v->desc_len + key_len); /* public key metadata */
	put_be64(out + 88, md_size);
	put_be64(out + 96, 0); /* descriptors */
	put_be64(out + 104, v->desc_len);

	u8 *aux = out + HEADER_SIZE + auth_len;
	memcpy(aux, v->desc, v->desc_len);
	if (sign) {
		memcpy(aux + v->desc_len, testkey_avb_public, sizeof(testkey_avb_public));
		memcpy(aux + v->desc_len + sizeof(testkey_avb_public), md, md_size);
		struct sha256 s;
		u8 digest[32];
		sha256_init(&s);
		sha256_update(&s, out, HEADER_SIZE);
		sha256_update(&s, aux, aux_len);
		sha256_final(&s, digest);
		memcpy(out + HEADER_SIZE, digest, 32);
		rsa_sign(digest, out + HEADER_SIZE + 32);
	}

	size_t n = MAX(len, v->len); /* zeroes what the old blob left beyond the new one */
	int r = part_write(&v->part, out, n, v->offset);
	if (!r && v->in_footer && v->footer.vbmeta_size != len) {
		u8 raw[AVB_FOOTER_SIZE];
		v->footer.vbmeta_size = len;
		avb_footer_encode(&v->footer, raw);
		r = part_write(&v->part, raw, sizeof(raw), v->part.size - AVB_FOOTER_SIZE);
	}
	if (!r)
		r = part_sync(&v->part);
	if (!r) {
		u8 *check = xmalloc(n);
		if (part_read(&v->part, check, n, v->offset) || memcmp(check, out, n)) {
			msg("%s did not read back as written", v->part.name);
			r = EXIT_IO;
		}
		free(check);
	}
	free(out);
	return r;
}

/* ---- descriptors ---- */

static int hash_desc(struct reseal *rs, struct vbmeta *v, u8 *d, size_t n, int *dirty)
{
	u8 *f = d + 16;
	u32 nl = get_be32(f + 40), sl = get_be32(f + 44), dl = get_be32(f + 48);
	if (HASH_FIXED + (u64)nl + sl + dl > n - 16)
		return EXIT_BAD_INPUT;
	const u8 *name = f + HASH_FIXED, *salt = name + nl;
	u8 *digest = (u8 *)salt + sl;
	if (nl != strlen(rs->ramdisk_name) || memcmp(name, rs->ramdisk_name, nl))
		return EXIT_OK;
	rs->saw_ramdisk = true;
	if (strncmp((const char *)f + 8, "sha256", 32) || dl != 32) {
		msg("%s: %s is not hashed with sha256", v->part.name, rs->ramdisk_name);
		return EXIT_BAD_INPUT;
	}
	u64 size;
	u8 now[32];
	int r = bootimg_hashed_size(rs->ramdisk, &size);
	if (!r)
		r = image_digest(rs->ramdisk, size, salt, sl, now);
	if (r)
		return r;
	if (get_be64(f) != size || memcmp(digest, now, 32)) {
		put_be64(f, size);
		memcpy(digest, now, 32);
		(*dirty)++;
	}
	return EXIT_OK;
}

static int hashtree_desc(struct reseal *rs, struct vbmeta *v, u8 *d, size_t n, int *dirty)
{
	u8 *f = d + 16;
	u32 nl = get_be32(f + 88), sl = get_be32(f + 92), rl = get_be32(f + 96);
	if (HASHTREE_FIXED + (u64)nl + sl + rl > n - 16)
		return EXIT_BAD_INPUT;
	const u8 *name = f + HASHTREE_FIXED, *salt = name + nl;
	u8 *root = (u8 *)salt + sl;
	if (nl != 6 || memcmp(name, "vendor", 6))
		return EXIT_OK;
	rs->saw_vendor = true;
	u64 image_size = get_be64(f + 4), tree_offset = get_be64(f + 12), tree_size = get_be64(f + 20);
	u32 bs = get_be32(f + 28);
	bool sha1 = !strncmp((const char *)f + 56, "sha1", 32);
	if ((!sha1 && strncmp((const char *)f + 56, "sha256", 32)) || rl != (sha1 ? 20u : 32u) ||
	    bs != get_be32(f + 32) || bs < 512 || bs > 65536 || bs & (bs - 1) || tree_offset < image_size ||
	    tree_offset > rs->vendor->size || tree_size > rs->vendor->size - tree_offset) {
		msg("%s: vendor's hashtree is not one twinslot can rebuild", v->part.name);
		return EXIT_BAD_INPUT;
	}
	u8 *tree, now[32];
	u64 size;
	int r = hashtree(rs->vendor, image_size, bs, sha1, salt, sl, &tree, &size, now);
	if (r)
		return r;
	if (size != tree_size) {
		msg("%s: vendor's hashtree is %llu bytes, expected %llu", v->part.name, (unsigned long long)size,
		    (unsigned long long)tree_size);
		free(tree);
		return EXIT_BAD_INPUT;
	}
	if (memcmp(root, now, rl)) {
		r = part_write(rs->vendor, tree, (size_t)size, tree_offset);
		if (!r)
			r = part_sync(rs->vendor);
		/* The old error-correction data no longer matches; dm-verity works without it. */
		put_be32(f + 36, 0);
		put_be64(f + 40, 0);
		put_be64(f + 48, 0);
		memcpy(root, now, rl);
		(*dirty)++;
	}
	free(tree);
	return r;
}

static int reseal_blob(struct reseal *rs, struct vbmeta *v, bool top, bool *resigned);

/* The vbmeta in the edited image's footer, once (a chain may reach it, or nothing does). */
static int reseal_ramdisk_footer(struct reseal *rs, bool *resigned)
{
	if (!rs->ramdisk_footer_done) {
		struct vbmeta v;
		rs->ramdisk_footer_done = true;
		int r = vbmeta_load_footer(&v, rs->ramdisk);
		if (!r)
			r = reseal_blob(rs, &v, false, &rs->ramdisk_footer_resigned);
		else if (!v.in_footer)
			r = EXIT_OK; /* no footer: vbmeta's own descriptor is the only one */
		vbmeta_free(&v);
		if (r)
			return r;
	}
	*resigned = rs->ramdisk_footer_resigned;
	return EXIT_OK;
}

/* The same for vendor's own footer (BOARD_AVB_VENDOR_KEY_PATH chains vbmeta to it). */
static int reseal_vendor_footer(struct reseal *rs, bool *resigned)
{
	if (!rs->vendor_footer_done) {
		struct vbmeta v;
		rs->vendor_footer_done = true;
		int r = vbmeta_load_footer(&v, rs->vendor);
		if (!r)
			r = reseal_blob(rs, &v, false, &rs->vendor_footer_resigned);
		else if (!v.in_footer)
			r = EXIT_OK;
		vbmeta_free(&v);
		if (r)
			return r;
	}
	*resigned = rs->vendor_footer_resigned;
	return EXIT_OK;
}

static int chain_desc(struct reseal *rs, struct vbmeta *v, const u8 *d, size_t n, int *dirty)
{
	const u8 *f = d + 16;
	u32 nl = get_be32(f + 4), kl = get_be32(f + 8);
	if (CHAIN_FIXED + (u64)nl + kl > n - 16 || nl >= 48) {
		desc_append(v, d, n);
		return EXIT_OK;
	}
	char part[64];
	memcpy(part, f + CHAIN_FIXED, nl);
	part[nl] = 0;
	bool resigned = false;
	int r = EXIT_OK;
	if (!strcmp(part, rs->ramdisk_name)) {
		/* boot or vendor_boot verified through its own footer. */
		r = reseal_ramdisk_footer(rs, &resigned);
	} else if (!strcmp(part, "vendor")) {
		r = reseal_vendor_footer(rs, &resigned);
	} else if (!strncmp(part, "vbmeta_", 7)) {
		snprintf(part + nl, sizeof(part) - nl, "_%c", slot_letter(rs->slot));
		if (dev_exists(part)) {
			struct vbmeta cv;
			if (!(r = vbmeta_load(&cv, part, true)))
				r = reseal_blob(rs, &cv, false, &resigned);
			vbmeta_free(&cv);
		}
	}
	if (r)
		return r;
	const u8 *key = f + CHAIN_FIXED + nl;
	if (!resigned || (kl == sizeof(testkey_avb_public) && !memcmp(key, testkey_avb_public, kl))) {
		desc_append(v, d, n);
		return EXIT_OK;
	}
	/* The chained vbmeta is now signed with the test key: point the chain at it. */
	size_t body = CHAIN_FIXED + nl + sizeof(testkey_avb_public), len = 16 + ALIGN_UP(body, 8);
	u8 *c = xcalloc(1, len);
	put_be64(c, TAG_CHAIN);
	put_be64(c + 8, len - 16);
	memcpy(c + 16, f, CHAIN_FIXED);
	put_be32(c + 16 + 8, sizeof(testkey_avb_public));
	memcpy(c + 16 + CHAIN_FIXED, f + CHAIN_FIXED, nl);
	memcpy(c + 16 + CHAIN_FIXED + nl, testkey_avb_public, sizeof(testkey_avb_public));
	desc_append(v, c, len);
	free(c);
	(*dirty)++;
	return EXIT_OK;
}

static int reseal_blob(struct reseal *rs, struct vbmeta *v, bool top, bool *resigned)
{
	int dirty = 0, r = EXIT_OK;
	const u8 *h = v->blob;
	u8 *desc = v->blob + HEADER_SIZE + get_be64(h + 12) + get_be64(h + 96);
	u64 dsize = get_be64(h + 104);
	for (u64 off = 0; off + 16 <= dsize && !r;) {
		u8 *d = desc + off;
		u64 body = get_be64(d + 8);
		if (body > dsize - off - 16) {
			msg("%s: a descriptor runs past the end", v->part.name);
			r = EXIT_BAD_INPUT;
			break;
		}
		u64 n = 16 + body;
		switch (get_be64(d)) {
		case TAG_HASH:
			if (!(r = hash_desc(rs, v, d, (size_t)n, &dirty)))
				desc_append(v, d, (size_t)n);
			break;
		case TAG_HASHTREE:
			if (!(r = hashtree_desc(rs, v, d, (size_t)n, &dirty)))
				desc_append(v, d, (size_t)n);
			break;
		case TAG_CHAIN:
			r = chain_desc(rs, v, d, (size_t)n, &dirty);
			break;
		default:
			desc_append(v, d, (size_t)n);
		}
		off += n;
	}
	if (!r && top) {
		u32 flags = get_be32(v->blob + FLAGS_OFF);
		if (flags & (FLAG_HASHTREE_DISABLED | FLAG_VERIFICATION_DISABLED)) {
			put_be32(v->blob + FLAGS_OFF, flags & ~(FLAG_HASHTREE_DISABLED | FLAG_VERIFICATION_DISABLED));
			dirty++;
		}
	}
	if (!r && dirty)
		r = vbmeta_sign_write(v);
	if (!r) {
		rs->changed += dirty;
		*resigned = dirty > 0;
	}
	return r;
}

int avb_reseal(int slot, const struct part *ramdisk, const char *ramdisk_name, const struct part *vendor, int *changed)
{
	char name[32];
	snprintf(name, sizeof(name), "vbmeta_%c", slot_letter(slot));
	*changed = 0;
	struct reseal rs = {.slot = slot, .ramdisk = ramdisk, .vendor = vendor, .ramdisk_name = ramdisk_name};
	bool resigned, top = dev_exists(name);
	int r = EXIT_OK;
	if (top) {
		struct vbmeta v;
		if (!(r = vbmeta_load(&v, name, true)))
			r = reseal_blob(&rs, &v, true, &resigned);
		vbmeta_free(&v);
	}
	/* A footer no chain reached is kept true too, though only vbmeta's copy of its descriptor is used. */
	if (!r)
		r = reseal_ramdisk_footer(&rs, &resigned);
	/* Vendor's footer only when nothing else described it: then it is the one a chain would verify. */
	if (!r && !rs.saw_vendor)
		r = reseal_vendor_footer(&rs, &resigned);
	/* An image whose descriptor lives elsewhere still holds the old digest. */
	if (!r && top && (!rs.saw_ramdisk || !rs.saw_vendor))
		msg("warning: the vbmeta chain of slot %c does not describe %s; its old digest is not updated",
		    slot_letter(slot), !rs.saw_ramdisk && !rs.saw_vendor ? "the boot image or vendor"
				       : rs.saw_vendor ? ramdisk_name : "vendor");
	*changed = rs.changed;
	return r;
}

/* ---- whole-chain check and re-seal (avb-check) ---- */

struct alg_info {
	const char *name;
	bool sha512;
	int bits;
};

static const struct alg_info *alg_info(u32 type)
{
	static const struct alg_info a[] = {
		[1] = {"SHA256_RSA2048", false, 2048}, [2] = {"SHA256_RSA4096", false, 4096},
		[3] = {"SHA256_RSA8192", false, 8192}, [4] = {"SHA512_RSA2048", true, 2048},
		[5] = {"SHA512_RSA4096", true, 4096},  [6] = {"SHA512_RSA8192", true, 8192},
	};
	return type && type < ARRAY_SIZE(a) ? &a[type] : NULL;
}

/* Verifies a vbmeta signature with an AVB public key blob (header, n, rr). */
static bool rsa_verify(const u8 *pub, size_t publen, u32 alg_type, const u8 *sig, size_t siglen,
		       const u8 *digest, size_t dlen)
{
	const struct alg_info *ai = alg_info(alg_type);
	if (!ai || dlen != (ai->sha512 ? 64 : 32))
		return false;
	int bytes = ai->bits / 8, limbs = bytes / 4;
	if (publen != (size_t)(8 + 2 * bytes) || siglen != (size_t)bytes ||
	    get_be32(pub) != (u32)ai->bits)
		return false;
	u32 n0inv = get_be32(pub + 4), n[MAX_LIMBS], rr[MAX_LIMBS], s[MAX_LIMBS], am[MAX_LIMBS];
	u32 x[MAX_LIMBS], one[MAX_LIMBS], out[MAX_LIMBS];
	memset(one, 0, sizeof(one));
	memset(out, 0, sizeof(out));
	one[0] = 1;
	limbs_from_be(n, pub + 8, limbs);
	limbs_from_be(rr, pub + 8 + bytes, limbs);
	limbs_from_be(s, sig, limbs);
	mont_mul(am, s, rr, n, n0inv, limbs);
	mont_mul(x, one, rr, n, n0inv, limbs);
	for (int i = 16; i >= 0; i--) {
		mont_mul(x, x, x, n, n0inv, limbs);
		if ((65537 >> i) & 1)
			mont_mul(x, x, am, n, n0inv, limbs);
	}
	mont_mul(out, x, one, n, n0inv, limbs);
	u8 got[MAX_KEY_BYTES], em[MAX_KEY_BYTES];
	limbs_to_be(got, out, limbs);
	static const u8 di256[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
				     0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
	static const u8 di512[19] = {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
				     0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40};
	const u8 *di = ai->sha512 ? di512 : di256;
	size_t ps = (size_t)bytes - 3 - 19 - dlen;
	if ((size_t)bytes < 3 + 19 + dlen)
		return false;
	em[0] = 0;
	em[1] = 1;
	memset(em + 2, 0xff, ps);
	em[2 + ps] = 0;
	memcpy(em + 3 + ps, di, 19);
	memcpy(em + 3 + ps + 19, digest, dlen);
	u8 diff = 0;
	for (int i = 0; i < bytes; i++)
		diff |= got[i] ^ em[i];
	return diff == 0;
}

struct cnode {
	char base[64], partname[64];
	struct part own;
	struct vbmeta v;
	bool dirty, resigned;
};

struct hchain {
	int slot;
	char suffix;
	bool fix, quiet;
	int found, errors, written;
	bool super_tried, super_open;
	struct part super;
	struct lp_metadata m;
	char stack[8][64];
};

static void c_super_release(struct hchain *cx)
{
	if (cx->super_open) {
		lp_free(&cx->m);
		part_close(&cx->super);
		cx->super_open = false;
	}
}

static bool c_super(struct hchain *cx)
{
	if (!cx->super_tried) {
		cx->super_tried = true;
		if (dev_exists("super") && super_read_slot(&cx->super, cx->fix, cx->slot, &cx->m) == EXIT_OK)
			cx->super_open = true;
	}
	return cx->super_open;
}

static bool c_try(struct hchain *cx, const char *name, bool write, struct part *out, char *resolved,
		  size_t cap)
{
	if (dev_exists(name)) {
		if (part_open(out, name, write))
			return false;
		snprintf(resolved, cap, "%s", name);
		return true;
	}
	if (c_super(cx)) {
		int i = lp_find_partition(&cx->m, name);
		if (i >= 0 && cx->m.parts[i].nextents) {
			part_logical(out, cx->super.fd, &cx->m.parts[i]);
			snprintf(resolved, cap, "%s", name);
			return true;
		}
	}
	return false;
}

/* A descriptor partition name with the slot suffix first, then plain; physical or a logical super partition. */
static bool c_resolve(struct hchain *cx, const char *base, bool write, struct part *out, char *resolved,
		      size_t cap)
{
	char cand[128];
	if (!base[0] || strlen(base) >= 63)
		return false;
	snprintf(cand, sizeof(cand), "%s_%c", base, cx->suffix);
	if (c_try(cx, cand, write, out, resolved, cap))
		return true;
	return strcmp(cand, base) && c_try(cx, base, write, out, resolved, cap);
}

static void c_missing(struct hchain *cx, const char *node, const char *kind, const char *base)
{
	out("bad %s: %s %s: partition not found (tried %s_%c and %s)", node, kind, base, base, cx->suffix, base);
	cx->found++;
	cx->errors++;
}

static void c_node_free(struct cnode *n)
{
	vbmeta_free(&n->v);
	part_close(&n->own);
}

static int c_node_load(struct cnode *n)
{
	n->v.part = n->own;
	n->v.part.own_fd = false;
	if (n->own.size < 4)
		return EXIT_BAD_INPUT;
	u8 magic[4];
	if (part_read(&n->own, magic, 4, 0))
		return EXIT_IO;
	u64 room;
	if (!memcmp(magic, "AVB0", 4)) {
		n->v.offset = 0;
		n->v.in_footer = false;
		room = n->own.size;
	} else {
		struct avb_footer f;
		if (avb_footer_read(&n->own, &f))
			return EXIT_BAD_INPUT;
		n->v.offset = f.vbmeta_offset;
		n->v.in_footer = true;
		n->v.footer = f;
		room = n->own.size - AVB_FOOTER_SIZE - n->v.offset;
	}
	return vbmeta_load_blob(&n->v, room);
}

static void c_sig(struct hchain *cx, struct cnode *n, const u8 *chain_key, size_t chain_key_len,
		  bool *dirty)
{
	const u8 *h = n->v.blob;
	u32 type = get_be32(h + 28);
	if (!type) {
		if (!cx->quiet)
			out("ok %s: unsigned", n->partname);
		return;
	}
	const struct alg_info *ai = alg_info(type);
	if (!ai) {
		out("bad %s: signature: unsupported algorithm %u", n->partname, type);
		cx->found++;
		if (cx->fix)
			*dirty = true;
		else
			cx->errors++;
		return;
	}
	u64 auth = get_be64(h + 12), aux = get_be64(h + 20);
	u64 hoff = get_be64(h + 32), hsz = get_be64(h + 40), soff = get_be64(h + 48), ssz = get_be64(h + 56);
	u64 ko = get_be64(h + 64), kl = get_be64(h + 72);
	if (hoff > auth || hsz > auth - hoff || soff > auth || ssz > auth - soff || ko > aux || kl > aux - ko) {
		out("bad %s: signature: header offsets are out of range", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	const u8 *auxp = n->v.blob + HEADER_SIZE + auth;
	size_t dlen = ai->sha512 ? 64 : 32;
	u8 digest[64];
	if (ai->sha512) {
		struct sha512 s;
		sha512_init(&s);
		sha512_update(&s, n->v.blob, HEADER_SIZE);
		sha512_update(&s, auxp, (size_t)aux);
		sha512_final(&s, digest);
	} else {
		struct sha256 s;
		sha256_init(&s);
		sha256_update(&s, n->v.blob, HEADER_SIZE);
		sha256_update(&s, auxp, (size_t)aux);
		sha256_final(&s, digest);
	}
	bool ok = hsz == dlen && !memcmp(n->v.blob + HEADER_SIZE + hoff, digest, dlen);
	const u8 *key = chain_key_len ? chain_key : auxp + ko;
	size_t key_len = chain_key_len ? chain_key_len : (size_t)kl;
	if (ok && !rsa_verify(key, key_len, type, n->v.blob + HEADER_SIZE + soff, (size_t)ssz, digest, dlen))
		ok = false;
	if (ok) {
		if (!cx->quiet)
			out("ok %s: signature %s", n->partname, ai->name);
		return;
	}
	out("bad %s: signature does not verify", n->partname);
	cx->found++;
	if (cx->fix)
		*dirty = true;
	else
		cx->errors++;
}

static void c_hash(struct hchain *cx, struct cnode *n, u8 *d, size_t nb, bool *dirty)
{
	u8 *f = d + 16;
	if (nb < 16 + HASH_FIXED) {
		out("bad %s: hash descriptor is truncated", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	u32 nl = get_be32(f + 40), sl = get_be32(f + 44), dl = get_be32(f + 48);
	if ((u64)HASH_FIXED + nl + sl + dl > nb - 16 || nl >= sizeof(n->base) || dl != 32 ||
	    strncmp((const char *)f + 8, "sha256", 32)) {
		out("bad %s: hash descriptor uses an unsupported layout or algorithm", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	char base[64] = "";
	if (nl) {
		memcpy(base, f + HASH_FIXED, nl);
		base[nl] = 0;
	}
	struct part tp;
	char resolved[64];
	bool own = nl == 0;
	if (own) {
		tp = n->own;
		tp.own_fd = false;
		snprintf(base, sizeof(base), "%s", n->base);
	} else if (!c_resolve(cx, base, false, &tp, resolved, sizeof(resolved))) {
		c_missing(cx, n->partname, "hash", base);
		return;
	}
	u64 want = get_be64(f), actual = want;
	if (!strcmp(base, "boot") || !strcmp(base, "vendor_boot")) {
		u64 bs;
		if (bootimg_hashed_size(&tp, &bs) == EXIT_OK)
			actual = bs;
	}
	const u8 *salt = f + HASH_FIXED + nl;
	u8 *digest = (u8 *)salt + sl;
	if (actual > tp.size) {
		out("bad %s: hash %s: image size is past the partition end", n->partname, base);
		cx->found++;
		cx->errors++;
		if (!own)
			part_close(&tp);
		return;
	}
	u8 now[32];
	int r = image_digest(&tp, actual, salt, sl, now);
	if (r) {
		out("bad %s: hash %s: cannot read the partition", n->partname, base);
		cx->found++;
		cx->errors++;
	} else if (want != actual || memcmp(digest, now, 32)) {
		out("bad %s: hash %s (%llu bytes): %s", n->partname, base, (unsigned long long)actual,
		    want != actual ? "image size changed and digest differs" : "digest does not match");
		cx->found++;
		if (cx->fix) {
			put_be64(f, actual);
			memcpy(digest, now, 32);
			*dirty = true;
		} else {
			cx->errors++;
		}
	} else if (!cx->quiet) {
		out("ok %s: hash %s (%llu bytes)", n->partname, base, (unsigned long long)actual);
	}
	if (!own)
		part_close(&tp);
}

static int c_ht_build(const struct part *p, u64 image_size, u32 bs, bool sha1, const u8 *salt, u32 sl,
		      u8 **tree, u64 *tsz, u8 root[32])
{
	if (!image_size || image_size > p->size || bs < 512 || bs > 65536 || (bs & (bs - 1)))
		return EXIT_BAD_INPUT;
	if (image_size <= bs) {
		u8 *buf = xcalloc(1, bs);
		int r = part_read(p, buf, (size_t)image_size, 0);
		if (!r)
			salted_digest(sha1, salt, sl, buf, bs, root);
		free(buf);
		*tree = NULL;
		*tsz = 0;
		return r;
	}
	return hashtree(p, image_size, bs, sha1, salt, sl, tree, tsz, root);
}

static void c_hashtree(struct hchain *cx, struct cnode *n, u8 *d, size_t nb, bool *dirty)
{
	u8 *f = d + 16;
	if (nb < 16 + HASHTREE_FIXED) {
		out("bad %s: hashtree descriptor is truncated", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	u32 nl = get_be32(f + 88), sl = get_be32(f + 92), rl = get_be32(f + 96);
	if ((u64)HASHTREE_FIXED + nl + sl + rl > nb - 16 || nl >= 63) {
		out("bad %s: hashtree descriptor lengths are out of range", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	bool sha1 = !strncmp((const char *)f + 56, "sha1", 32);
	if ((!sha1 && strncmp((const char *)f + 56, "sha256", 32)) || (rl != 0 && rl != (sha1 ? 20u : 32u))) {
		out("bad %s: hashtree descriptor uses an unsupported hash algorithm", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	u64 image_size = get_be64(f + 4), tree_offset = get_be64(f + 12), tree_size = get_be64(f + 20);
	u32 bs = get_be32(f + 28);
	if (bs != get_be32(f + 32)) {
		out("bad %s: hashtree descriptor block sizes differ", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	char base[64] = "";
	if (nl) {
		memcpy(base, f + HASHTREE_FIXED, nl);
		base[nl] = 0;
	}
	struct part tp;
	char resolved[64];
	bool own = nl == 0;
	if (own) {
		tp = n->own;
		tp.own_fd = false;
		snprintf(base, sizeof(base), "%s", n->base);
	} else if (!c_resolve(cx, base, cx->fix, &tp, resolved, sizeof(resolved))) {
		c_missing(cx, n->partname, "hashtree", base);
		return;
	}
	const u8 *salt = f + HASHTREE_FIXED + nl;
	u8 *root = (u8 *)salt + sl;
	if (image_size > tp.size || tree_offset < image_size || tree_offset > tp.size ||
	    tree_size > tp.size - tree_offset) {
		out("bad %s: hashtree %s: layout is past the partition end", n->partname, base);
		cx->found++;
		cx->errors++;
		if (!own)
			part_close(&tp);
		return;
	}
	u8 *tree = NULL;
	u64 tsz = 0;
	u8 now[32];
	int r = c_ht_build(&tp, image_size, bs, sha1, salt, sl, &tree, &tsz, now);
	if (r || tsz != tree_size) {
		out("bad %s: hashtree %s: %s", n->partname, base,
		    r ? "cannot read or build the tree" : "tree size does not match the descriptor");
		cx->found++;
		cx->errors++;
		free(tree);
		if (!own)
			part_close(&tp);
		return;
	}
	bool root_ok = rl == 0 || !memcmp(root, now, rl), tree_ok = true;
	if (tsz) {
		u8 *disk = xmalloc((size_t)tsz);
		if (part_read(&tp, disk, (size_t)tsz, tree_offset) || memcmp(disk, tree, (size_t)tsz))
			tree_ok = false;
		free(disk);
	}
	if (root_ok && tree_ok) {
		if (!cx->quiet)
			out("ok %s: hashtree %s (%llu bytes, tree %llu bytes at %llu)", n->partname, base,
			    (unsigned long long)image_size, (unsigned long long)tsz,
			    (unsigned long long)tree_offset);
		free(tree);
		if (!own)
			part_close(&tp);
		return;
	}
	out("bad %s: hashtree %s: %s%s", n->partname, base, !root_ok ? "root digest differs" : "",
	    !tree_ok ? " tree data differs" : "");
	cx->found++;
	if (!cx->fix) {
		cx->errors++;
	} else if (tsz && (r = part_write(&tp, tree, (size_t)tsz, tree_offset))) {
		cx->errors++;
	} else {
		if (tsz)
			r = part_sync(&tp);
		if (r) {
			cx->errors++;
		} else {
			put_be32(f + 36, 0);
			put_be64(f + 40, 0);
			put_be64(f + 48, 0);
			if (rl)
				memcpy(root, now, rl);
			*dirty = true;
		}
	}
	free(tree);
	if (!own)
		part_close(&tp);
}

static void c_process(struct hchain *cx, struct cnode *n, bool top, const u8 *chain_key,
		      size_t chain_key_len, int depth);

static void c_chain(struct hchain *cx, struct cnode *n, const u8 *d, size_t nb, bool *desc_dirty, int depth)
{
	const u8 *f = d + 16;
	if (nb < 16 + CHAIN_FIXED) {
		out("bad %s: chain descriptor is truncated", n->partname);
		cx->found++;
		cx->errors++;
		desc_append(&n->v, d, nb);
		return;
	}
	u32 nl = get_be32(f + 4), kl = get_be32(f + 8);
	if ((u64)CHAIN_FIXED + nl + kl > nb - 16 || nl == 0 || nl >= 63 || kl == 0) {
		out("bad %s: chain descriptor lengths are out of range", n->partname);
		cx->found++;
		cx->errors++;
		desc_append(&n->v, d, nb);
		return;
	}
	char base[64];
	memcpy(base, f + CHAIN_FIXED, nl);
	base[nl] = 0;
	const u8 *key = f + CHAIN_FIXED + nl;
	struct part cp;
	char resolved[64];
	if (!c_resolve(cx, base, cx->fix, &cp, resolved, sizeof(resolved))) {
		c_missing(cx, n->partname, "chain", base);
		desc_append(&n->v, d, nb);
		return;
	}
	struct cnode child;
	memset(&child, 0, sizeof(child));
	snprintf(child.base, sizeof(child.base), "%s", base);
	snprintf(child.partname, sizeof(child.partname), "%s", resolved);
	child.own = cp;
	if (c_node_load(&child)) {
		out("bad %s: chain %s: %s holds no vbmeta image", n->partname, base, resolved);
		cx->found++;
		cx->errors++;
		c_node_free(&child);
		desc_append(&n->v, d, nb);
		return;
	}
	int found_before = cx->found, errors_before = cx->errors;
	c_process(cx, &child, false, key, kl, depth + 1);
	bool resigned = child.resigned;
	if (cx->found == found_before && cx->errors == errors_before && !cx->quiet)
		out("ok %s: chain %s -> %s", n->partname, base, resolved);
	c_node_free(&child);
	if (resigned && !(kl == sizeof(testkey_avb_public) && !memcmp(key, testkey_avb_public, kl))) {
		size_t body = CHAIN_FIXED + (size_t)nl + sizeof(testkey_avb_public);
		size_t len = 16 + ALIGN_UP(body, 8);
		u8 *c = xcalloc(1, len);
		put_be64(c, TAG_CHAIN);
		put_be64(c + 8, len - 16);
		memcpy(c + 16, f, CHAIN_FIXED);
		put_be32(c + 16 + 8, sizeof(testkey_avb_public));
		memcpy(c + 16 + CHAIN_FIXED, f + CHAIN_FIXED, nl);
		memcpy(c + 16 + CHAIN_FIXED + nl, testkey_avb_public, sizeof(testkey_avb_public));
		desc_append(&n->v, c, len);
		free(c);
		*desc_dirty = true;
	} else {
		desc_append(&n->v, d, nb);
	}
}

static void c_process(struct hchain *cx, struct cnode *n, bool top, const u8 *chain_key,
		      size_t chain_key_len, int depth)
{
	const u8 *h = n->v.blob;
	u64 auth = get_be64(h + 12), aux = get_be64(h + 20);
	u64 doff = get_be64(h + 96), dsz = get_be64(h + 104);
	if (n->v.len < HEADER_SIZE || n->v.len != (u64)HEADER_SIZE + auth + aux || auth > MAX_BLOB ||
	    aux > MAX_BLOB || doff > aux || dsz > aux - doff || depth >= (int)ARRAY_SIZE(cx->stack)) {
		out("bad %s: vbmeta header is malformed", n->partname);
		cx->found++;
		cx->errors++;
		return;
	}
	for (int i = 0; i < depth; i++) {
		if (!strcmp(cx->stack[i], n->partname)) {
			out("bad %s: vbmeta chain loops", n->partname);
			cx->found++;
			cx->errors++;
			return;
		}
	}
	snprintf(cx->stack[depth], sizeof(cx->stack[depth]), "%s", n->partname);
	bool dirty = false;
	c_sig(cx, n, chain_key, chain_key_len, &dirty);
	if (top) {
		u32 flags = get_be32(n->v.blob + FLAGS_OFF);
		if (flags & (FLAG_HASHTREE_DISABLED | FLAG_VERIFICATION_DISABLED)) {
			out("bad %s: flags %u disable verification", n->partname, flags);
			cx->found++;
			if (cx->fix) {
				put_be32(n->v.blob + FLAGS_OFF,
					 flags & ~(FLAG_HASHTREE_DISABLED | FLAG_VERIFICATION_DISABLED));
				dirty = true;
			} else {
				cx->errors++;
			}
		}
	}
	n->v.desc = NULL;
	n->v.desc_len = 0;
	const u8 *dbase = n->v.blob + HEADER_SIZE + auth + doff;
	u64 off = 0;
	bool malformed = false;
	while (off + 16 <= dsz) {
		const u8 *d = dbase + off;
		u64 tag = get_be64(d), body = get_be64(d + 8);
		if (body > dsz - off - 16) {
			out("bad %s: a descriptor runs past the descriptor area", n->partname);
			cx->found++;
			cx->errors++;
			malformed = true;
			break;
		}
		size_t nb = (size_t)(16 + body);
		if (tag == TAG_HASH) {
			c_hash(cx, n, (u8 *)d, nb, &dirty);
			desc_append(&n->v, d, nb);
		} else if (tag == TAG_HASHTREE) {
			c_hashtree(cx, n, (u8 *)d, nb, &dirty);
			desc_append(&n->v, d, nb);
		} else if (tag == TAG_CHAIN) {
			c_chain(cx, n, d, nb, &dirty, depth);
		} else {
			desc_append(&n->v, d, nb);
		}
		off += nb;
	}
	if (!malformed && off != dsz) {
		out("bad %s: trailing bytes in the descriptor area", n->partname);
		cx->found++;
		cx->errors++;
		malformed = true;
	}
	if (dirty && cx->fix && !malformed) {
		bool signed_key = get_be32(n->v.blob + 28) != 0 || !n->v.in_footer;
		if (vbmeta_sign_write(&n->v)) {
			out("bad %s: re-sealing failed", n->partname);
			cx->errors++;
		} else {
			cx->written++;
			n->resigned = signed_key;
			out("re-sealed %s", n->partname);
		}
	}
}

static int c_pass(int slot, bool fix, bool quiet, int *found, int *errors, int *written)
{
	struct hchain cx;
	memset(&cx, 0, sizeof(cx));
	cx.slot = slot;
	cx.suffix = slot_letter(slot);
	cx.fix = fix;
	cx.quiet = quiet;
	struct cnode top;
	memset(&top, 0, sizeof(top));
	snprintf(top.base, sizeof(top.base), "vbmeta");
	struct part own;
	char resolved[64];
	if (!c_resolve(&cx, "vbmeta", fix, &own, resolved, sizeof(resolved))) {
		out("bad vbmeta: partition not found (tried vbmeta_%c and vbmeta)", slot_letter(slot));
		cx.found++;
		cx.errors++;
	} else {
		snprintf(top.partname, sizeof(top.partname), "%s", resolved);
		top.own = own;
		if (c_node_load(&top)) {
			out("bad %s: holds no vbmeta image", top.partname);
			cx.found++;
			cx.errors++;
			c_node_free(&top);
		} else {
			c_process(&cx, &top, true, NULL, 0, 0);
			c_node_free(&top);
		}
	}
	c_super_release(&cx);
	*found = cx.found;
	*errors = cx.errors;
	*written = cx.written;
	return EXIT_OK;
}

int avb_bootchain(int slot, bool fix, int *changed)
{
	int found = 0, errors = 0, written = 0;
	*changed = 0;
	c_pass(slot, fix, false, &found, &errors, &written);
	if (fix && found > 0 && errors == 0) {
		int f2 = 0, e2 = 0, w2 = 0;
		c_pass(slot, false, true, &f2, &e2, &w2);
		if (f2 || e2) {
			out("verification after re-sealing failed: %d problem(s) remain", f2 + e2);
			*changed = written;
			return EXIT_BAD_INPUT;
		}
		out("verified: re-sealed %d vbmeta image(s); the boot chain now matches", written);
	} else if (found || errors) {
		out("boot chain has %d problem(s); %s", found, fix ? "not all could be fixed" : "run without --check to re-seal");
	}
	*changed = written;
	if (errors || (!fix && found))
		return EXIT_BAD_INPUT;
	return EXIT_OK;
}
