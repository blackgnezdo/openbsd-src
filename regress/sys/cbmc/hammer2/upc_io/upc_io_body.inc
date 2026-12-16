static int
hammer2_upc_io(struct vnode *vp, off_t off, char *dst, const char *src,
    size_t len)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_pfs_t *pmp = ip->pmp;
	off_t base;
	size_t pos, n, valid;
	char *block;
	int error = 0;

	if (off < 0 || len == 0 || len > MAXBSIZE || off > LLONG_MAX - len)
		return (EINVAL);
	block = hammer2_upc_get(pmp->upc);
	if (src != NULL)
		rw_enter_write(&ip->upc_lock);
	else
		rw_enter_read(&ip->upc_lock);
	if (off + len > ip->meta.size) {
		error = EIO;
		goto out;
	}
	while (len != 0) {
		pos = off & HAMMER2_PBUFMASK;
		base = off - pos;
		n = MIN(len, HAMMER2_PBUFSIZE - pos);
		valid = MIN(ip->meta.size - base, HAMMER2_PBUFSIZE);
		/*
		 * For a partial overwrite, read in the missing bytes
		 * before replacing the portion being written. The
		 * strategy code supplies zeros for holes.
		 */
		if (src == NULL || pos != 0 || n < valid) {
			error = hammer2_block_io(vp, base, block, 0);
			if (error)
				break;
		}
		if (src != NULL) {
			memcpy(block + pos, src, n);
			memset(block + valid, 0, HAMMER2_PBUFSIZE - valid);
			error = hammer2_block_io(vp, base, block, 1);
			if (error)
				break;
			src += n;
		} else {
			memcpy(dst, block + pos, n);
			dst += n;
		}
		off += n;
		len -= n;
	}
out:
	rw_exit(&ip->upc_lock);
	hammer2_upc_put(pmp->upc, block);
	return (error == EAGAIN ? EIO : error);
}
