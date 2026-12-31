#include <linux/init.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/cred.h>
#include <linux/xattr.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/security.h>
#include <linux/posix_acl.h>
#include "nomount.h"
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
#include <linux/fileattr.h>
#endif

/*** Helpers ***/

/** UID gating **/
static bool nm_block_isolated_uids = false;

static noinline bool nm_uid_array_has(const struct nm_uid_array *arr, uid_t uid)
{
    for (int i = 0; i < arr->count; i++)
        if (arr->uids[i] >= uid) return arr->uids[i] == uid;
    return false;
}

static __always_inline bool nm_is_uid_blocked_rcu(uid_t uid)
{
    struct nm_uid_array *arr;
    if (unlikely(READ_ONCE(nm_block_isolated_uids)) && (uid % 100000U) >= 90000U) return true;
    return unlikely((arr = rcu_dereference(nm_uids))) && nm_uid_array_has(arr, uid);
}

static __always_inline bool nm_uid_filter_active(void)
{
    return READ_ONCE(nm_block_isolated_uids) || rcu_access_pointer(nm_uids);
}

static __always_inline bool nm_is_uid_blocked(uid_t uid)
{
    if (likely(!nm_uid_filter_active())) return false;
    rcu_guard();
    return nm_is_uid_blocked_rcu(uid);
}

/** Node and rule lookup **/
static __always_inline bool nm_child_matches(struct nm_node *node, const char *name, size_t len)
{
    if (unlikely(node->name_len != len)) return false;
    const char *child_name = nm_node_name(node);
    return child_name[0] == name[0] && child_name[len - 1] == name[len - 1] && !memcmp(child_name, name, len);
}

static bool nm_rules_overlap(const struct nm_rule *a, const struct nm_rule *b)
{
    unsigned int lo = max(a->target_uid, b->target_uid), hi = min(a->uid_end, b->uid_end);
    if (lo > hi) return false;
    if (a->deny_start > b->deny_start) swap(a, b);
    if (a->deny_start && a->deny_start <= lo && lo <= a->deny_end) {
        if (a->deny_end >= hi) return false;
        lo = a->deny_end + 1;
    }
    return !(b->deny_start && b->deny_start <= lo && b->deny_end >= hi);
}

static struct nm_rule *nm_rule_for_uid(struct nm_rule_array *arr, unsigned int uid)
{
    struct nm_rule *fallback = NULL;
    if (!arr) return NULL;
    if (!arr->uid_count) return arr->rules;

    struct nm_rule *r = arr->rules, *end = r + arr->count;
    if (arr->uid_count != arr->count) fallback = r++;
    while (r < end) {
        if (r->target_uid > uid) break;
        if (uid <= r->uid_end) {
            if (r->deny_start && uid >= r->deny_start && uid <= r->deny_end) { r++; continue; }
            return r;
        }
        r++;
    }
    return fallback;
}

static inline struct nm_rule *nm_select_rule(struct nm_node *node, unsigned int uid)
{
    return nm_rule_for_uid(rcu_dereference_check(node->rules, lockdep_is_held(&nm_mutex)), uid);
}

static struct nm_node *nm_find_child(struct nm_node *parent, const char *name, size_t len)
{
    struct nm_child_array *children;
    struct nm_child *entries;
    u32 tag, hash, bucket, i;

    if (!parent || !(children = rcu_dereference_check(parent->children, lockdep_is_held(&nm_mutex))))
        return NULL;
    entries = nm_entries(children);
    tag = nm_name_tag(name, len);
    if (!children->bucket_slots) {
        for (i = 0; i < children->count; i++)
            if (entries[i].tag == tag && !memcmp(nm_node_name(entries[i].node), name, len))
                return entries[i].node;
        return NULL;
    }
    hash = nm_name_hash(name, len);
    bucket = nm_child_bucket(children, hash);
    for (i = children->starts[bucket]; i < children->starts[bucket + 1]; i++)
        if (entries[i].hash == hash && entries[i].tag == tag && !memcmp(nm_node_name(entries[i].node), name, len))
            return entries[i].node;
    return NULL;
}

static bool nm_resolve_rule_from_node(struct nm_node *node, uid_t fsuid, struct nm_rule_info *out)
{
    struct nm_rule *rule = nm_select_rule(node, fsuid);
    if (!rule) return false;

    out->flags = rule->flags;
    out->v_ino = node->v_ino;
    out->r_path = rule->r_path;
    out->node = (rule->flags & NM_FLAG_WHITEOUT) ? NULL : node;
    if (out->node) atomic_inc(&out->node->refs);
    if (out->r_path.dentry) path_get(&out->r_path);
    return true;
}

/** Inode initialization **/
static void nm_init_inode_secctx(struct inode *inode, struct inode *r_inode)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
    struct lsm_context cp = { };
    if (security_inode_getsecctx(r_inode, &cp) || !cp.context) return;
    (void)security_inode_notifysecctx(inode, cp.context, cp.len);
    security_release_secctx(&cp);
#else
    void *ctx = NULL;
    u32 ctxlen = 0;
    if (security_inode_getsecctx(r_inode, &ctx, &ctxlen) || !ctx) return;
    (void)security_inode_notifysecctx(inode, ctx, ctxlen);
    security_release_secctx(ctx, ctxlen);
#endif
}

static void nm_init_prealloc_inode(struct inode *inode, struct nm_inode_info *info, unsigned long v_ino)
{
    struct inode *r_inode = info->r_path.dentry ? d_backing_inode(info->r_path.dentry) : NULL;

    info->r_inode = r_inode;
    info->direct_ok = r_inode && S_ISREG(r_inode->i_mode) && inode->i_sb->s_magic != OVERLAYFS_SUPER_MAGIC && nm_is_direct_fs_supported(r_inode->i_sb);
    inode->i_ino = v_ino;
    inode->i_private = info;
    inode->i_mode   = r_inode ? nm_visible_mode(r_inode->i_mode) : (S_IFDIR | 0755);
    inode->i_size   = r_inode ? i_size_read(r_inode) : 4096;
    inode->i_blocks = r_inode ? r_inode->i_blocks  : 8;
    inode->i_uid    = r_inode ? r_inode->i_uid     : GLOBAL_ROOT_UID;
    inode->i_gid    = r_inode ? r_inode->i_gid     : GLOBAL_ROOT_GID;
    if (S_ISDIR(inode->i_mode)) {
        set_nlink(inode, 2);
        inode->i_op = &nm_dir_iops;
        inode->i_fop = &nm_dir_fops;
    } else {
        inode->i_op = &nm_file_iops;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
        inode->i_fop = (r_inode->i_fop && r_inode->i_fop->mmap_prepare) ? &nm_file_fops_mmap_prepare : &nm_file_fops;
#else
        inode->i_fop = &nm_file_fops;
#endif
    }

    if (nm_is_immutable_fs(inode->i_sb)) {
        if (inode->i_sb->s_root)
            nm_sync_inode_times(inode, d_backing_inode(inode->i_sb->s_root));
    } else if (r_inode) {
        nm_sync_inode_times(inode, r_inode);
    }

    if (r_inode) {
#if defined(CONFIG_FS_POSIX_ACL) && LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
        inode->i_acl = inode->i_default_acl = ACL_DONT_CACHE;
#endif
        inode->i_rdev = r_inode->i_rdev;
        inode->i_mapping = r_inode->i_mapping;
        if (nm_is_immutable_fs(inode->i_sb) || inode->i_sb->s_magic == EXT4_SUPER_MAGIC || inode->i_sb->s_magic == F2FS_SUPER_MAGIC || inode->i_sb->s_magic == OVERLAYFS_SUPER_MAGIC)
            nm_init_inode_secctx(inode, r_inode);
    }
    inode->i_flags |= S_NOATIME | S_NOCMTIME | S_NOSEC;
    if (!r_inode) inode->i_flags |= S_PRIVATE;
    if (!S_ISLNK(inode->i_mode)) inode->i_opflags |= IOP_NOFOLLOW;
}

/** Backing name validation **/
static __always_inline bool nm_backing_name_matches(struct dentry *dentry, struct dentry *parent, const struct qstr *name, unsigned int *hash)
{
    const char *wanted;
    unsigned int len, seq;
    bool valid;

    rcu_read_lock();
    wanted = READ_ONCE(name->name);
    len = READ_ONCE(name->len);
    seq = raw_seqcount_begin(&dentry->d_seq);
    valid = READ_ONCE(dentry->d_parent) == parent && !d_unlinked(dentry) &&
            READ_ONCE(dentry->d_name.len) == len && !memcmp(READ_ONCE(dentry->d_name.name), wanted, len);
    *hash = READ_ONCE(dentry->d_name.hash);
    if (read_seqcount_retry(&dentry->d_seq, seq)) valid = false;
    rcu_read_unlock();
    return valid;
}

/** Inode attribute helpers **/
static bool nm_inode_matches_attrs(struct inode *inode, struct inode *r_inode)
{
    return !r_inode || nm_inode_is_new(inode) || (inode->i_mode == nm_visible_mode(r_inode->i_mode) && uid_eq(inode->i_uid, r_inode->i_uid) && gid_eq(inode->i_gid, r_inode->i_gid));
}

static bool nm_rebound_dentry(struct dentry *dentry, struct dentry *old)
{
    struct inode *old_inode;
    struct dentry *parent;
    const char *oname, *dname;
    unsigned int oseq, dseq, len;

    if (!dentry || !old || d_mountpoint(dentry) || (READ_ONCE(dentry->d_flags) & DCACHE_OP_REVALIDATE))
        return false;
    if ((old_inode = READ_ONCE(old->d_inode)) && READ_ONCE(old_inode->i_nlink))
        return false;

    oseq = raw_seqcount_begin(&old->d_seq);
    parent = READ_ONCE(old->d_parent);
    len = READ_ONCE(old->d_name.len);
    oname = READ_ONCE(old->d_name.name);

    dseq = raw_seqcount_begin(&dentry->d_seq);
    dname = READ_ONCE(dentry->d_name.name);
    if (READ_ONCE(dentry->d_parent) != parent || d_unlinked(dentry) || READ_ONCE(dentry->d_name.len) != len)
        return false;
    if (read_seqcount_retry(&old->d_seq, oseq) || read_seqcount_retry(&dentry->d_seq, dseq))
        return false;

    return !memcmp(dname, oname, len) &&
           !read_seqcount_retry(&old->d_seq, oseq) && !read_seqcount_retry(&dentry->d_seq, dseq);
}

/** RCU node/inode lifecycle **/
static atomic_t nm_pending_node_rcu = ATOMIC_INIT(0);

static void nm_node_rcu_free(struct rcu_head *head)
{
    struct nm_node *node = container_of(head, struct nm_node, rcu);
    kfree(rcu_dereference_raw(node->children));
    nm_node_put(node->parent);
    kfree(node);
    atomic_dec(&nm_pending_node_rcu);
}

static void nm_node_put(struct nm_node *node)
{
    if (node && atomic_dec_and_test(&node->refs)) {
        atomic_inc(&nm_pending_node_rcu);
        call_rcu(&node->rcu, nm_node_rcu_free);
    }
}

static inline void nm_destroy_virtual_inode(struct inode *inode)
{
    struct nm_inode_info *info = READ_ONCE(inode->i_private);
    if (!info) return;

    WRITE_ONCE(inode->i_private, NULL);
    nm_node_put(info->node);
    if (info->r_path.dentry) path_put(&info->r_path);
    kfree_rcu(info, rcu);
}

static inline struct nm_dir_ops *nm_get_dir_ops(struct inode *inode)
{
    struct nm_dir_ops *ops = nm_get_nm_iop(smp_load_acquire(&inode->i_op));
    return ops ? ops : nm_get_nm_fop(smp_load_acquire(&inode->i_fop));
}

static inline void nm_destroy_hijacked_inode(struct inode *inode)
{
    struct nm_dir_ops *ops = nm_get_dir_ops(inode);
    struct nm_node *node;

    if (!ops || !(node = xchg(&ops->node, NULL))) return;

    if (inode->i_op == &ops->fake_iop) smp_store_release(&inode->i_op, ops->orig_iop);
    if (inode->i_fop == &ops->fake_fop) smp_store_release(&inode->i_fop, ops->orig_fop);
    nm_node_put(node);
    kfree_rcu(ops, rcu);
}

/** Dentry revalidation **/
static __always_inline int nm_revalidate_backing_child(struct inode *parent_inode, struct inode *inode,
                                       const struct qstr *name, struct dentry *dentry,
                                       struct nm_inode_info *info, unsigned int flags)
{
    struct nm_inode_info *pinfo = (smp_load_acquire(&parent_inode->i_op) == &nm_dir_iops) ? READ_ONCE(parent_inode->i_private) : NULL;
    struct inode *b_dir = pinfo ? pinfo->r_inode : NULL;
    struct dentry *backing_parent, *pinned, *backing;
    int mask = MAY_EXEC, ret;
    unsigned int hash;
    bool valid;

    if (!b_dir) return nm_drop_dentry(dentry, flags);
    backing_parent = pinfo->r_path.dentry;
    if ((READ_ONCE(backing_parent->d_flags) & (DCACHE_OP_HASH | DCACHE_OP_COMPARE)) &&
        !nm_backing_exact_names(b_dir))
        goto slow_lookup;

    if (flags & LOOKUP_RCU) mask |= MAY_NOT_BLOCK;
    if ((ret = nm_inode_permission(b_dir, mask))) return (flags & LOOKUP_RCU) ? -ECHILD : ret;

    if (!(pinned = READ_ONCE(info->r_path.dentry)) || !nm_backing_name_matches(pinned, backing_parent, name, &hash))
        goto slow_lookup;

    ret = 1;
    if (unlikely(READ_ONCE(pinned->d_flags) & DCACHE_OP_REVALIDATE)) {
        const struct dentry_operations *dops = READ_ONCE(pinned->d_op);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
        ret = nm_call_orig_revalidate(dops, b_dir,
            &(struct qstr){ .name = name->name, .len = name->len, .hash = hash },
            pinned, flags & LOOKUP_RCU);
#else
        ret = nm_call_orig_revalidate(dops, b_dir, name, pinned, flags & LOOKUP_RCU);
#endif
    }
    if (ret > 0) {
        if (pinned != READ_ONCE(info->r_path.dentry)) goto slow_lookup;
        valid = d_is_positive(pinned) && nm_inode_matches_attrs(inode, info->r_inode);
        return valid ? 1 : nm_drop_dentry(dentry, flags);
    }
    if (flags & LOOKUP_RCU) return -ECHILD;
    if (ret < 0) return ret;
    d_invalidate(pinned);

slow_lookup:
    if (flags & LOOKUP_RCU) return -ECHILD;
    backing = nm_lookup_one_len_unlocked(name->name, backing_parent, name->len);
    if (IS_ERR(backing)) return PTR_ERR(backing);
    valid = backing == READ_ONCE(info->r_path.dentry) && d_is_positive(backing) && nm_inode_matches_attrs(inode, info->r_inode);
    dput(backing);
    return valid ? 1 : nm_drop_dentry(dentry, flags);
}

static int nm_d_revalidate_common(struct inode *parent_inode, const struct qstr *name, struct dentry *dentry, unsigned int flags)
{
    struct nm_node *parent_node = NULL;
    struct inode *inode = READ_ONCE(dentry->d_inode);
    bool virtual = inode && nm_inode_is_virtual(inode);
    struct nm_dir_ops *iop = NULL;
    struct nm_rule_array *arr;
    struct nm_rule *rule = NULL;
    bool match_rule = false;

    if (unlikely(!parent_inode)) return 1;
    if ((flags & LOOKUP_RENAME_TARGET) && virtual)
        return (flags & LOOKUP_RCU) ? -ECHILD : -EPERM;

    if (!(flags & LOOKUP_RCU)) rcu_read_lock();
    const struct inode_operations *parent_iop = rcu_dereference(parent_inode->i_op);
    if (parent_iop == &nm_dir_iops) {
        struct nm_inode_info *pinfo = rcu_dereference(parent_inode->i_private);
        parent_node = pinfo ? pinfo->node : NULL;
    } else if ((iop = nm_get_nm_iop(parent_iop))) {
        parent_node = rcu_dereference(iop->node);
    }

    bool inherit = false;
    if (!virtual && (!parent_node || !rcu_access_pointer(parent_node->children))) goto done;

    bool uid_active = nm_uid_filter_active();
    uid_t fsuid = 0;
    if (unlikely(uid_active)) {
        fsuid = current_fsuid().val;
        if (nm_is_uid_blocked_rcu(fsuid)) goto done;
    }

    struct nm_inode_info *bound = virtual ? rcu_dereference(inode->i_private) : NULL;
    struct nm_node *node = bound ? bound->node : NULL;
    inherit = bound && !node;
    if (!node || READ_ONCE(node->parent) != parent_node || !nm_child_matches(node, name->name, name->len) || !(arr = rcu_dereference(node->rules))) {
        node = nm_find_child(parent_node, name->name, name->len);
        arr = node ? rcu_dereference(node->rules) : NULL;
    }
    if (arr)
        rule = arr->uid_count ? nm_rule_for_uid(arr, uid_active ? fsuid : current_fsuid().val) : arr->rules;
    if (rule) {
        if (rule->flags & NM_FLAG_WHITEOUT)
            match_rule = !inode;
        else if (bound)
            match_rule = bound->node == node &&
                         inode->i_op == ((rule->flags & NM_FLAG_IS_DIR) ? &nm_dir_iops : &nm_file_iops) &&
                         bound->opaque == !!(rule->flags & NM_FLAG_OPAQUE) &&
                         (!bound->r_inode || READ_ONCE(bound->r_inode->i_nlink)) &&
                         bound->r_path.mnt == rule->r_path.mnt &&
                         (bound->r_path.dentry == rule->r_path.dentry || nm_rebound_dentry(bound->r_path.dentry, rule->r_path.dentry)) &&
                         nm_inode_matches_attrs(inode, bound->r_inode);
    }

done:
    if (!rule && !virtual) {
        const struct dentry_operations *orig = iop && READ_ONCE(dentry->d_op) == &iop->fake_dops ? nm_get_orig_dops(iop) : NULL;
        if (!(flags & LOOKUP_RCU)) rcu_read_unlock();
        return nm_call_orig_revalidate(orig, parent_inode, name, dentry, flags);
    }
    if (!(flags & LOOKUP_RCU)) rcu_read_unlock();

    if (match_rule) return 1;
    if (!rule && inherit)
        return nm_revalidate_backing_child(parent_inode, inode, name, dentry, bound, flags);
    return nm_drop_dentry(dentry, flags);
}


/** Inode cache **/
static int nm_cached_inode_set(struct inode *inode, void *data) { return 0; }
static int nm_cached_inode_test(struct inode *inode, void *data)
{
    struct nm_rule_info *rule = data;
    struct nm_inode_info *info;

    if (!nm_inode_is_virtual(inode)) return 0;
    info = READ_ONCE(inode->i_private);
    return info && info->node == rule->node && path_equal(&info->r_path, &rule->r_path) &&
           info->opaque == !!(rule->flags & NM_FLAG_OPAQUE) && nm_inode_matches_attrs(inode, info->r_inode);
}

/** Path rebinding **/
static int nm_rebind_path(struct nm_rule_info *rule_info)
{
    struct dentry *dentry = rule_info->r_path.dentry;
    struct inode *old_inode = READ_ONCE(dentry->d_inode), *new_inode;
    struct dentry *parent, *new;
    umode_t mode;
    const char *name;
    unsigned seq;
    u16 len;

    if (old_inode && old_inode->i_nlink) return 0;

    if (old_inode) mode = old_inode->i_mode & S_IFMT;
    else if (rule_info->flags & NM_FLAG_IS_DIR) mode = S_IFDIR;
    else mode = S_IFREG;

    for (;;) {
        seq = raw_seqcount_begin(&dentry->d_seq);
        parent = dget_parent(dentry);
        name = dentry->d_name.name;
        len = dentry->d_name.len;
        if (!read_seqcount_retry(&dentry->d_seq, seq)) break;
        dput(parent);
    }

    if (!d_backing_inode(parent)) {
        dput(parent);
        return -ENOENT;
    }

    new = nm_lookup_one_len_unlocked(name, parent, len);
    dput(parent);
    if (IS_ERR(new)) return PTR_ERR(new);

    new_inode = d_backing_inode(new);
    if (!d_is_positive(new) || new->d_sb != dentry->d_sb || !new_inode || nm_inode_is_virtual(new_inode)
        || d_mountpoint(new) || ((new_inode->i_mode ^ mode) & S_IFMT)) {
        dput(new);
        return -ENOENT;
    }

    dput(rule_info->r_path.dentry);
    rule_info->r_path.dentry = new;
    return 0;
}

/** Rule materialization **/
static struct dentry *nm_materialize_rule(struct inode *dir, struct dentry *dentry, struct nm_rule_info *rule_info, unsigned int flags)
{
    struct nm_inode_info *info = NULL;
    struct inode *inode;
    struct dentry *res = ERR_PTR(-ENOMEM);

    if (rule_info->flags & NM_FLAG_WHITEOUT) goto negative_dentry;
    if (flags & LOOKUP_RENAME_TARGET) { res = ERR_PTR(-EPERM); goto out; }
    if (rule_info->r_path.dentry && rule_info->node) {
        int err = nm_rebind_path(rule_info);
        if (err == -ENOENT) goto negative_dentry;
        if (err) { res = ERR_PTR(err); goto out; }
    }

    bool private_dir = !rule_info->node && S_ISDIR(d_inode(rule_info->r_path.dentry)->i_mode);
    unsigned long key = (unsigned long)rule_info->node ?: (unsigned long)rule_info->r_path.dentry;
    inode = private_dir ? new_inode(dir->i_sb) :
            iget5_locked(dir->i_sb, key, nm_cached_inode_test, nm_cached_inode_set, rule_info);
    if (!inode) goto out;

    if (private_dir || nm_inode_is_new(inode)) {
        if (!(info = kmalloc(sizeof(*info), GFP_KERNEL))) {
            if (private_dir) iput(inode);
            else iget_failed(inode);
            goto out;
        }
        *info = (struct nm_inode_info){
            .r_path = rule_info->r_path, .node = rule_info->node,
            .opaque = rule_info->flags & NM_FLAG_OPAQUE,
        };
        nm_init_prealloc_inode(inode, info, rule_info->v_ino);
        if (!private_dir) unlock_new_inode(inode);
    }
    res = d_splice_alias(inode, dentry);
    if (!IS_ERR(res))
        nm_hijack_dentry_ops(dir, res ? res : dentry, true);
    if (info) return res;
    goto out;

negative_dentry:
    d_drop(dentry);
    res = NULL;
out:
    nm_node_put(rule_info->node);
    if (rule_info->r_path.dentry) path_put(&rule_info->r_path);
    return res;
}

/** Iterate / Readdir **/
#define NM_CNT_GLOBAL(v) ((v) & 0xFFFFU)
#define NM_CNT_UID(v)    ((v) >> 16)

struct nm_proxy_ctx {
    struct dir_context ctx;
    struct dir_context *orig_ctx;
    struct nm_node *dir_node;
    uid_t fsuid;
    u16 filter_mask;
    bool emitted, stopped;
    bool native_view;
};

static bool nm_rule_needs_readdir(struct nm_node *node, struct nm_rule *rule)
{
    if (rule->flags & NM_FLAG_WHITEOUT) return !(node->flags & NM_NODE_NATIVE_ABSENT);
    return !(node->flags & NM_NODE_NATIVE_FILE) || rule->dtype != DT_REG;
}

static inline u16 nm_filter_bit(const char *name, int len)
{
    return 1U << ((len + name[0] + name[len >> 1] + name[len - 1]) & 15);
}

static NM_ACTOR_RET nm_actor_proxy(struct dir_context *ctx, const char *name, int namelen, loff_t offset, u64 ino, unsigned int d_type)
{
    struct nm_proxy_ctx *proxy = container_of(ctx, struct nm_proxy_ctx, ctx);
    struct dir_context *orig_ctx = proxy->orig_ctx;
    NM_ACTOR_RET ret;

    if (proxy->dir_node && likely(namelen > 0)) {
        if (proxy->filter_mask != 0xFFFF && !(proxy->filter_mask & nm_filter_bit(name, namelen))) goto emit;
        rcu_guard();
        struct nm_node *node = nm_find_child(proxy->dir_node, name, namelen);
        struct nm_rule *rule = node ? nm_select_rule(node, proxy->fsuid) : NULL;
        if (unlikely(rule && (!proxy->native_view || nm_rule_needs_readdir(node, rule)))) {
            proxy->ctx.pos = offset;
            return NM_ACTOR_CONTINUE;
        }
    }

emit:
    orig_ctx->pos = proxy->ctx.pos;
    ret = orig_ctx->actor(orig_ctx, name, namelen, offset, ino, d_type);
    proxy->ctx.pos = orig_ctx->pos;
    proxy->emitted = true;
    if (unlikely(ret != NM_ACTOR_CONTINUE)) proxy->stopped = true;

    return ret;
}

static inline unsigned char nm_mode_to_dtype(umode_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG:  return DT_REG;
	case S_IFDIR:  return DT_DIR;
	case S_IFLNK:  return DT_LNK;
	case S_IFCHR:  return DT_CHR;
	case S_IFBLK:  return DT_BLK;
	case S_IFIFO:  return DT_FIFO;
	case S_IFSOCK: return DT_SOCK;
	default:       return DT_UNKNOWN;
	}
}

static DEFINE_SPINLOCK(nm_cursor_lock);
static DEFINE_HASHTABLE(nm_cursor_ht, 6);

enum { NM_CURSOR_NATIVE, NM_CURSOR_VIRTUAL, NM_CURSOR_EOF };

struct nm_cursor_state {
    loff_t base_pos;
    u32 max_emitted;
    u16 frag;
    u8 phase;
};

struct nm_dir_cursor {
    struct hlist_node ht_node;
    struct file *file;
    struct nm_cursor_state st;
};

static inline bool nm_has_inline_cursor(struct file *file)
{
    if (BITS_PER_LONG == 64 && file->f_op == &nm_dir_fops) {
        struct nm_inode_info *info = READ_ONCE(file_inode(file)->i_private);
        return info && !info->r_path.dentry;
    }
    return false;
}

static struct nm_cursor_state nm_cursor_unpack(struct file *file)
{
    u64 v = (unsigned long)READ_ONCE(file->private_data);
    return (struct nm_cursor_state){ .base_pos = v ? 2 : 0, .max_emitted = v >> 32,
                                    .frag = (u16)(v >> 16), .phase = v & 3 };
}

static void nm_cursor_pack(struct file *file, const struct nm_cursor_state *st)
{
    u64 v = ((u64)st->max_emitted << 32) | ((u64)st->frag << 16) | BIT(2) | st->phase;
    WRITE_ONCE(file->private_data, (void *)(unsigned long)v);
}

static inline bool nm_cursor_bucket_empty(struct file *file)
{
    return hlist_empty(&nm_cursor_ht[hash_min((unsigned long)file, HASH_BITS(nm_cursor_ht))]);
}

static struct nm_dir_cursor *nm_cursor_find_locked(struct file *file)
{
    struct nm_dir_cursor *cur;
    hash_for_each_possible(nm_cursor_ht, cur, ht_node, (unsigned long)file)
        if (cur->file == file) return cur;
    return NULL;
}

static struct nm_cursor_state nm_cursor_get(struct file *file)
{
    struct nm_cursor_state st = { 0 };
    struct nm_dir_cursor *cur;
    if (likely(nm_cursor_bucket_empty(file))) return st;
    spin_lock(&nm_cursor_lock);
    if ((cur = nm_cursor_find_locked(file))) st = cur->st;
    spin_unlock(&nm_cursor_lock);
    return st;
}

static void nm_cursor_commit(struct file *file, struct nm_dir_cursor *alloc, const struct nm_cursor_state *st)
{
    struct nm_dir_cursor *cur;
    spin_lock(&nm_cursor_lock);
    cur = nm_cursor_find_locked(file);
    if (!cur && alloc) {
        cur = alloc;
        cur->file = file;
        hash_add(nm_cursor_ht, &cur->ht_node, (unsigned long)file);
        alloc = NULL;
    }
    if (cur) cur->st = *st;
    spin_unlock(&nm_cursor_lock);
    kfree(alloc);
}

static void nm_cursor_del(struct file *file)
{
    struct nm_dir_cursor *cur;
    if (likely(nm_cursor_bucket_empty(file))) return;
    spin_lock(&nm_cursor_lock);
    if ((cur = nm_cursor_find_locked(file))) hash_del(&cur->ht_node);
    spin_unlock(&nm_cursor_lock);
    kfree(cur);
}

static inline loff_t nm_cursor_base(loff_t eof)
{
    loff_t limit = LLONG_MAX, reserve = 0x100000000LL;
#ifdef CONFIG_COMPAT
    if (in_compat_syscall()) { limit = INT_MAX; reserve = 0x100000LL; }
#endif
    return (eof >= 0 && eof <= limit - reserve) ? max_t(loff_t, eof + 1, 2) : limit - reserve + 1;
}

static loff_t nm_cursor_seek(struct file *file, struct nm_cursor_state *st, loff_t offset, int whence, bool *was_virtual)
{
    *was_virtual = st->phase != NM_CURSOR_NATIVE;
    if (*was_virtual && whence == SEEK_CUR && !offset) return file->f_pos;
    if (whence != SEEK_SET || (u64)offset - st->base_pos > st->max_emitted) return -1;
    st->frag = 0;
    st->phase = NM_CURSOR_VIRTUAL;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
    file->f_version = 0;
#endif
    return file->f_pos = offset;
}

static loff_t nm_dir_llseek(struct file *file, loff_t offset, int whence)
{
    bool inline_cur = nm_has_inline_cursor(file), was_virtual = false;
    struct nm_dir_ops *nm_fop;
    struct nm_cursor_state st = { 0 };
    loff_t ret = -1;

    if (inline_cur) {
        st = nm_cursor_unpack(file);
        if (st.base_pos && (ret = nm_cursor_seek(file, &st, offset, whence, &was_virtual)) >= 0) {
            if (whence == SEEK_SET) nm_cursor_pack(file, &st);
            return ret;
        }
    } else if (unlikely(!nm_cursor_bucket_empty(file))) {
        struct nm_dir_cursor *cur;
        spin_lock(&nm_cursor_lock);
        if ((cur = nm_cursor_find_locked(file)))
            ret = nm_cursor_seek(file, &cur->st, offset, whence, &was_virtual);
        spin_unlock(&nm_cursor_lock);
        if (ret >= 0) return ret;
    }

    nm_fop = inline_cur ? NULL : nm_get_nm_fop(file->f_op);
    ret = (nm_fop ? nm_fop->orig_fop->llseek : default_llseek)(file, offset, whence);
    if (unlikely(was_virtual) && ret >= 0) {
        if (inline_cur) {
            st.frag = 0;
            st.phase = NM_CURSOR_NATIVE;
            nm_cursor_pack(file, &st);
        } else {
            struct nm_dir_cursor *cur;
            spin_lock(&nm_cursor_lock);
            if ((cur = nm_cursor_find_locked(file))) {
                cur->st.frag = 0;
                cur->st.phase = NM_CURSOR_NATIVE;
            }
            spin_unlock(&nm_cursor_lock);
        }
    }
    return ret;
}

static int nm_emit_virtual_children(struct file *file, struct dir_context *ctx, struct nm_node *dir_node,
                                    uid_t fsuid, struct file *real_file, loff_t new_base,
                                    struct nm_cursor_state *st)
{
    if (!dir_node) return 0;

    bool inline_cur = BITS_PER_LONG == 64 && !real_file;
    bool has_cursor = inline_cur || st->base_pos != 0, dirty = !new_base;
    if (new_base && new_base != st->base_pos)
        *st = (struct nm_cursor_state){ .base_pos = new_base };

    loff_t base = st->base_pos;
    u32 id = new_base ? 0 : (u32)(ctx->pos - base);
    if (st->frag) {
        rcu_guard();
        struct nm_child_array *array = rcu_dereference(dir_node->children);
        if (array && (id >= (u32)array->count || nm_child_frag(nm_entries(array)[id].hash) != st->frag)) {
            for (u32 i = 0; i < (u32)array->count; i++)
                if (nm_child_frag(nm_entries(array)[i].hash) == st->frag) { id = i; break; }
        }
        st->frag = 0;
    }

    char name_buf[NAME_MAX + 1];
    struct nm_dir_cursor *alloc = NULL;
    st->phase = NM_CURSOR_EOF;
    for (;; id++) {
        int name_len = 0;
        unsigned long v_ino = 0;
        unsigned char d_type = 0;
        bool has_more = false;
        u32 cur_frag = 0;

        rcu_read_lock();
        struct nm_child_array *array = rcu_dereference(dir_node->children);
        if (array && id < (u32)array->count) {
            struct nm_child *entries = nm_entries(array);
            struct nm_node *node = entries[id].node;
            struct nm_rule *rule = nm_select_rule(node, fsuid);
            has_more = true;
            if (rule && !(rule->flags & NM_FLAG_WHITEOUT) && (real_file != file || nm_rule_needs_readdir(node, rule))) {
                cur_frag = nm_child_frag(entries[id].hash);
                name_len = node->name_len;
                memcpy(name_buf, nm_node_name(node), name_len);
                v_ino = node->v_ino;
                d_type = rule->dtype;
            }
        }
        rcu_read_unlock();
        if (!has_more) break;
        if (!name_len) continue;

        if (!has_cursor && !alloc && !(alloc = kmalloc(sizeof(*alloc), GFP_KERNEL)))
            return -ENOMEM;
        dirty = true;
        ctx->pos = base + id;
        if (!dir_emit(ctx, name_buf, name_len, v_ino, d_type)) {
            st->frag = cur_frag;
            st->phase = NM_CURSOR_VIRTUAL;
            break;
        }
    }

    if (dirty) {
        ctx->pos = base + id;
        st->max_emitted = max(st->max_emitted, id);
        if (inline_cur) nm_cursor_pack(file, st);
        else nm_cursor_commit(file, alloc, st);
    }
    return 0;
}

static int nm_iterate_backing(struct file *file, struct file *real_file, struct dir_context *ctx, const struct file_operations *fop)
{
    struct inode *inode = file_inode(real_file);
    bool shared = fop->iterate_shared != NULL;
    int ret;

    if (file == real_file) return nm_call_iterate(file, ctx, fop);
    if (shared) down_read_nested(&inode->i_rwsem, I_MUTEX_CHILD);
    else inode_lock_nested(inode, I_MUTEX_CHILD);
    ret = IS_DEADDIR(inode) ? -ENOENT : nm_call_iterate(real_file, ctx, fop);
    if (shared) inode_unlock_shared(inode);
    else inode_unlock(inode);
    return ret;
}

static int nm_iterate_view(struct file *file, struct dir_context *ctx, const struct file_operations *fop,
                           struct nm_node *dir_node, struct file *real_file, struct nm_cursor_state *st,
                           uid_t fsuid, u16 filter_mask, bool need_emit)
{
    bool native_view = real_file == file;
    loff_t prev;
    int res;

    if (unlikely(!native_view && nm_is_uid_blocked(fsuid)))
        return 0;
    if (unlikely(st->phase == NM_CURSOR_VIRTUAL))
        return nm_emit_virtual_children(file, ctx, dir_node, fsuid, real_file, 0, st);
    if (!fop) {
        if (ctx->pos < 2 && !dir_emit_dots(file, ctx)) return 0;
        return nm_emit_virtual_children(file, ctx, dir_node, fsuid, real_file, 2, st);
    }
    if (unlikely(!dir_node || !rcu_access_pointer(dir_node->children)))
        return nm_iterate_backing(file, real_file, ctx, fop);

    struct nm_proxy_ctx proxy_ctx = {
        .ctx.actor = nm_actor_proxy, .ctx.pos = ctx->pos, .orig_ctx = ctx,
        .dir_node = filter_mask ? dir_node : NULL, .fsuid = fsuid,
        .filter_mask = filter_mask, .native_view = native_view,
    };
    do {
        prev = proxy_ctx.ctx.pos;
        res = nm_iterate_backing(file, real_file, &proxy_ctx.ctx, fop);
    } while (!res && !proxy_ctx.emitted && prev != proxy_ctx.ctx.pos);
    ctx->pos = proxy_ctx.ctx.pos;
    if (res < 0 || proxy_ctx.stopped) return res;
    if (proxy_ctx.emitted && !nm_native_readdir_eof(file_inode(real_file), ctx->pos)) return res;
    if (!need_emit) return res;
    return nm_emit_virtual_children(file, ctx, dir_node, fsuid, real_file, nm_cursor_base(ctx->pos), st);
}

/*** i_op / s_op / f_op Hijacking Hooks ***/
static struct dentry *nm_hijacked_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
    const struct inode_operations *orig_iop;
    struct nm_rule_info rule_info;
    struct nm_dir_ops *nm_iop = NULL;
    struct dentry *res, *target;
    bool found = false, has_node = false;

    rcu_read_lock();
    orig_iop = rcu_dereference(dir->i_op);
    if (likely((nm_iop = nm_get_nm_iop(orig_iop)))) {
        orig_iop = nm_iop->orig_iop;
        struct nm_node *dir_node = rcu_dereference(nm_iop->node);
        struct nm_node *node = nm_find_child(dir_node, dentry->d_name.name, dentry->d_name.len);
        has_node = node != NULL;
        if (has_node) {
            uid_t fsuid = current_fsuid().val;
            if (likely(!nm_is_uid_blocked_rcu(fsuid))) found = nm_resolve_rule_from_node(node, fsuid, &rule_info);
        }
    }
    rcu_read_unlock();

    if (found)
        return nm_materialize_rule(dir, dentry, &rule_info, flags);

    if (likely(orig_iop && orig_iop->lookup)) {
        target = (res = orig_iop->lookup(dir, dentry, flags)) ? res : dentry;
        if (likely(!IS_ERR(target)) && has_node && !nm_is_pseudo_fs(dir->i_sb))
            nm_hijack_dentry_ops(dir, target, false);
        return res;
    }
    return ERR_PTR(-EOPNOTSUPP);
}

static int nm_hijacked_iterate_dir(struct file *file, struct dir_context *ctx)
{
    const struct file_operations *orig_fop;
    struct nm_node *n, *dir_node = NULL;
    struct nm_dir_ops *nm_fop;
    struct nm_cursor_state st = nm_cursor_get(file);
    uid_t fsuid = current_fsuid().val;
    u16 filter_mask = 0;
    bool need_emit = false;
    int res;

    if (unlikely(st.phase == NM_CURSOR_EOF)) return 0;

    rcu_read_lock();
    orig_fop = rcu_dereference(file->f_op);
    if ((nm_fop = nm_get_nm_fop(orig_fop))) {
        struct nm_child_array *array;
        orig_fop = nm_fop->orig_fop;
        if (!nm_is_uid_blocked_rcu(fsuid) && (n = rcu_dereference(nm_fop->node)) && (array = rcu_dereference(n->children))) {
            if (unlikely(st.phase == NM_CURSOR_VIRTUAL)) {
                need_emit = true;
            } else {
                u32 fcnt = smp_load_acquire(&n->filter_counts);
                u32 ecnt = smp_load_acquire(&n->emit_counts);

                need_emit = ecnt != 0;
                if (NM_CNT_GLOBAL(fcnt) || (fcnt && array->count > 64)) {
                    filter_mask = READ_ONCE(n->filter_mask);
                } else if (array->count <= 64 && (fcnt || (ecnt && !NM_CNT_GLOBAL(ecnt)))) {
                    struct nm_child *entries = nm_entries(array);
                    need_emit = NM_CNT_GLOBAL(ecnt) != 0;
                    for (int i = 0; i < array->count; i++) {
                        struct nm_node *child = entries[i].node;
                        struct nm_rule *rule = nm_select_rule(child, fsuid);
                        if (!rule || !nm_rule_needs_readdir(child, rule)) continue;
                        if (!(child->flags & NM_NODE_NATIVE_ABSENT))
                            filter_mask |= nm_filter_bit(nm_node_name(child), child->name_len);
                        if (!(rule->flags & NM_FLAG_WHITEOUT)) need_emit = true;
                        if ((filter_mask == 0xFFFF || !fcnt) && need_emit) break;
                    }
                }
            }
            if ((filter_mask || need_emit) && atomic_inc_not_zero(&n->refs))
                dir_node = n;
        }
    }
    rcu_read_unlock();

    if (unlikely(!orig_fop)) return -ENOTDIR;
    if (!dir_node)
        return unlikely(st.phase == NM_CURSOR_VIRTUAL) ? 0 : nm_call_iterate(file, ctx, orig_fop);
    res = nm_iterate_view(file, ctx, orig_fop, dir_node, file, &st, fsuid, filter_mask, need_emit);
    nm_node_put(dir_node);
    return res;
}

static int nm_hijacked_dir_release(struct inode *inode, struct file *file)
{
    struct nm_dir_ops *nm_fop = nm_get_nm_fop(file->f_op);
    const struct file_operations *orig_fop = nm_fop ? nm_fop->orig_fop : NULL;
    nm_cursor_del(file);
    return (orig_fop && orig_fop->release) ? orig_fop->release(inode, file) : 0;
}

static int nm_hijacked_unlink(struct inode *dir, struct dentry *dentry)
{
    const struct inode_operations *orig_iop;
    struct nm_dir_ops *nm_iop;
    struct nm_node *dir_node, *node;
    struct nm_rule *rule;
    struct inode *inode = d_inode(dentry);
    uid_t fsuid = current_fsuid().val;
    int ret;

    if (unlikely(!inode))
        return -ENOENT;

    orig_iop = smp_load_acquire(&dir->i_op);
    if ((nm_iop = nm_get_nm_iop(orig_iop)))
        orig_iop = nm_iop->orig_iop;
    if (unlikely(!nm_iop || !nm_inode_is_virtual(inode) || nm_is_uid_blocked(fsuid)))
        goto do_real_unlink;

    if (!mutex_trylock(&nm_mutex)) return -EBUSY;
    dir_node = rcu_dereference_protected(nm_iop->node, lockdep_is_held(&nm_mutex));
    node = nm_find_child(dir_node, dentry->d_name.name, dentry->d_name.len);
    if (unlikely(!node || !(rule = nm_select_rule(node, fsuid)) || (!rule->target_uid && !rule->uid_end))) {
        mutex_unlock(&nm_mutex);
        goto do_real_unlink;
    }

    ret = nm_del_rule_locked(node->path, node->path_len, rule->target_uid, rule->uid_end, rule->deny_start, rule->deny_end);
    mutex_unlock(&nm_mutex);
    if (ret)
        return ret;

    d_drop(dentry);
    return 0;

do_real_unlink:
    if (nm_inode_is_virtual(inode)) return -ENOENT;
    if (orig_iop && orig_iop->unlink)
        return orig_iop->unlink(dir, dentry);
    return -EPERM;
}

static inline const struct inode_operations *nm_get_real_iop(struct inode *dir)
{
    const struct inode_operations *iop = smp_load_acquire(&dir->i_op);
    struct nm_dir_ops *ops = nm_get_nm_iop(iop);
    return ops ? ops->orig_iop : iop;
}

static int nm_hijacked_rename(IDMAP_ARG struct inode *old_dir, struct dentry *old_dentry,
                               struct inode *new_dir, struct dentry *new_dentry, unsigned int flags)
{
    const struct inode_operations *orig_iop;
    struct inode *old_inode = d_inode(old_dentry);
    struct inode *new_inode = d_inode(new_dentry);

    if ((old_inode && nm_inode_is_virtual(old_inode)) || (new_inode && nm_inode_is_virtual(new_inode)))
        return -EPERM;

    orig_iop = nm_get_real_iop(old_dir);
    if (orig_iop && orig_iop->rename)
        return orig_iop->rename(IDMAP_CALL old_dir, old_dentry, new_dir, new_dentry, flags);
    return -EPERM;
}

static int nm_hijacked_rmdir(struct inode *dir, struct dentry *dentry)
{
    const struct inode_operations *orig_iop;
    struct inode *inode = d_inode(dentry);
    if (inode && nm_inode_is_virtual(inode))
        return -EPERM;
    orig_iop = nm_get_real_iop(dir);
    if (orig_iop && orig_iop->rmdir)
        return orig_iop->rmdir(dir, dentry);
    return -EPERM;
}

static int nm_hijacked_link(struct dentry *old_dentry, struct inode *dir, struct dentry *new_dentry)
{
    const struct inode_operations *orig_iop;
    struct inode *inode = d_inode(old_dentry);

    if (inode && nm_inode_is_virtual(inode))
        return -EPERM;
    orig_iop = nm_get_real_iop(dir);
    if (orig_iop && orig_iop->link)
        return orig_iop->link(old_dentry, dir, new_dentry);
    return -EPERM;
}

static int nm_hijacked_drop_inode(struct inode *inode)
{
    struct nm_sop *nm_sop;
    if (nm_inode_is_virtual(inode)) return 1;

    nm_sop = nm_get_nm_sop(smp_load_acquire(&inode->i_sb->s_op));
    if (nm_sop && nm_sop->orig_sop && nm_sop->orig_sop->drop_inode)
        return nm_sop->orig_sop->drop_inode(inode);

    return !inode->i_nlink || inode_unhashed(inode);
}

static void nm_hijacked_evict_inode(struct inode *inode)
{
    struct nm_sop *nm_sop;

    if (nm_inode_is_virtual(inode)) {
        nm_destroy_virtual_inode(inode);
        truncate_inode_pages_final(&inode->i_data);
        clear_inode(inode);
        return;
    }
    nm_destroy_hijacked_inode(inode);
    nm_sop = nm_get_nm_sop(smp_load_acquire(&inode->i_sb->s_op));
    if (nm_sop && nm_sop->orig_sop && nm_sop->orig_sop->evict_inode) {
        nm_sop->orig_sop->evict_inode(inode);
    } else {
        truncate_inode_pages_final(&inode->i_data);
        clear_inode(inode);
    }
}

static void nm_hijacked_put_super(struct super_block *sb)
{
    const struct super_operations *orig_sop;
    struct nm_sop *nm_sop;

    mutex_lock(&nm_mutex);
    orig_sop = smp_load_acquire(&sb->s_op);
    if ((nm_sop = nm_get_nm_sop(orig_sop))) {
        orig_sop = nm_sop->orig_sop;
        if (nm_sop->sb == sb) nm_unhook_superblock_locked(nm_sop);
    }
    mutex_unlock(&nm_mutex);

    if (orig_sop && orig_sop->put_super)
        orig_sop->put_super(sb);
}

/*** file / inode / superblock operations ***/

/** File operations **/
static int nm_open(struct inode *inode, struct file *file)
{
    struct nm_inode_info *info = inode->i_private;
    struct inode *r_inode;
    struct file *real_file;

    if (unlikely(!info)) return -ENODEV;
    if (unlikely(!info->r_path.dentry)) {
        file->private_data = NULL;
        return 0;
    }

    r_inode = info->r_inode;
    if (info->direct_ok && r_inode->i_nlink && nm_can_read_direct(file, r_inode)) {
        nm_sync_inode_size(inode, r_inode);
        file->private_data = NULL;
        return 0;
    }

    real_file = dentry_open(&info->r_path, (file->f_flags & ~(O_CREAT | O_EXCL | O_NOCTTY)), file->f_cred);
    if (IS_ERR(real_file)) return PTR_ERR(real_file);

    if (!S_ISDIR(inode->i_mode)) nm_sync_inode_size(inode, file_inode(real_file));
    file->private_data = real_file;
    return 0;
}

static int nm_release(struct inode *inode, struct file *file)
{
    if (nm_has_inline_cursor(file)) {
        file->private_data = NULL;
        return 0;
    }
    if (S_ISDIR(inode->i_mode)) nm_cursor_del(file);
    if (file->private_data) {
        fput(file->private_data);
        file->private_data = NULL;
    }
    return 0;
}

static loff_t nm_llseek(struct file *file, loff_t offset, int whence)
{
    struct file *real_file = file->private_data;
    loff_t ret;

    if (real_file && (whence == SEEK_DATA || whence == SEEK_HOLE)) {
        ret = vfs_llseek(real_file, offset, whence);
        if (ret >= 0) file->f_pos = ret;
    } else {
        ret = generic_file_llseek(file, offset, whence);
    }
    if (ret >= 0 && whence >= SEEK_END) nm_sync_inode_size(file_inode(file), file->f_mapping->host);
    return ret;
}

static ssize_t nm_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    struct file *file = iocb->ki_filp;
    struct file *real_file = file->private_data;
    ssize_t ret;

    if (!real_file) {
        if (unlikely(iocb->ki_flags & IOCB_DIRECT)) return -EINVAL;
        return generic_file_read_iter(iocb, to);
    }
    typeof(real_file->f_op->read_iter) read_iter = real_file->f_op->read_iter;
    if (!read_iter) return -EINVAL;
    if (unlikely(!is_sync_kiocb(iocb) && (iocb->ki_flags & IOCB_DIRECT))) return -EOPNOTSUPP;

    iocb->ki_filp = real_file;
    ret = read_iter(iocb, to);
    iocb->ki_filp = file;

    return ret;
}

static ssize_t nm_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    struct file *file = iocb->ki_filp;
    struct file *real_file = file->private_data;
    ssize_t ret;
    typeof(real_file->f_op->write_iter) write_iter = real_file ? real_file->f_op->write_iter : NULL;
    if (!write_iter) return -EINVAL;
    if (unlikely(!is_sync_kiocb(iocb) && (iocb->ki_flags & IOCB_DIRECT))) return -EOPNOTSUPP;

    iocb->ki_filp = real_file;
    ret = write_iter(iocb, from);
    iocb->ki_filp = file;
    if (ret > 0) nm_sync_inode_size(file_inode(file), file_inode(real_file));

    return ret;
}

static long nm_unlocked_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct file *real_file = file->private_data;
    if (!real_file || nm_is_immutable_fs(file_inode(file)->i_sb) || !real_file->f_op->unlocked_ioctl) return -ENOTTY;
    return real_file->f_op->unlocked_ioctl(real_file, cmd, arg);
}

#ifdef CONFIG_COMPAT
static long nm_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct file *real_file = file->private_data;
    if (!real_file || nm_is_immutable_fs(file_inode(file)->i_sb) || !real_file->f_op->compat_ioctl) return -ENOTTY;
    return real_file->f_op->compat_ioctl(real_file, cmd, arg);
}
#endif

static ssize_t nm_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
                              size_t len, unsigned int flags)
{
    struct file *real_file = in->private_data;

    if (!real_file) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
        return filemap_splice_read(in, ppos, pipe, len, flags);
#else
        return generic_file_splice_read(in, ppos, pipe, len, flags);
#endif
    }
    if (!real_file->f_op->splice_read) return -EINVAL;
    return real_file->f_op->splice_read(real_file, ppos, pipe, len, flags);
}

static ssize_t nm_splice_write(struct pipe_inode_info *pipe, struct file *out,
                               loff_t *ppos, size_t len, unsigned int flags)
{
    struct file *real_file = out->private_data;
    if (!real_file || !real_file->f_op->splice_write) return -EINVAL;
    return real_file->f_op->splice_write(pipe, real_file, ppos, len, flags);
}

static int nm_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
    struct file *real_file = file->private_data;
    if (!real_file) return file_write_and_wait_range(file, start, end);
    if (!real_file->f_op->fsync) return -EINVAL;
    return real_file->f_op->fsync(real_file, start, end, datasync);
}

/** Inode operations **/
#ifdef CONFIG_FS_POSIX_ACL
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
static struct posix_acl *nm_get_acl(struct inode *inode, int type, bool rcu)
#else
static struct posix_acl *nm_get_acl(struct inode *inode, int type)
#endif
{
    struct nm_inode_info *info = READ_ONCE(inode->i_private);
    struct inode *real = info ? info->r_inode : NULL;

    if (!real || !IS_POSIXACL(real)) return NULL;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
    if (rcu) {
        struct posix_acl *acl = get_cached_acl_rcu(real, type);
        return is_uncached_acl(acl) ? ERR_PTR(-ECHILD) : acl;
    }
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
    return get_inode_acl(real, type);
#else
    return get_acl(real, type);
#endif
}
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
static int nm_fileattr_get(struct dentry *dentry, struct file_kattr *fa)
#else
static int nm_fileattr_get(struct dentry *dentry, struct fileattr *fa)
#endif
{
    struct inode *inode = d_inode(dentry);
    struct nm_inode_info *info = inode->i_private;

    if (!info || !info->r_path.dentry || nm_is_immutable_fs(inode->i_sb)) return -ENOIOCTLCMD;
    return vfs_fileattr_get(info->r_path.dentry, fa);
}
#endif

static ssize_t nm_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
    struct nm_inode_info *info = d_backing_inode(dentry)->i_private;
    struct inode *r_inode;

    if (unlikely(!info)) return -EIO;
    if (!(r_inode = info->r_inode) || !r_inode->i_op->listxattr) return 0;
    return r_inode->i_op->listxattr(info->r_path.dentry, buffer, size);
}

static void nm_sync_inode_bytes(struct inode *v_inode, struct inode *r_inode)
{
    loff_t bytes;

    if (likely(READ_ONCE(v_inode->i_blocks) == READ_ONCE(r_inode->i_blocks) && READ_ONCE(v_inode->i_bytes) == READ_ONCE(r_inode->i_bytes))) return;
    bytes = inode_get_bytes(r_inode);
    spin_lock(&v_inode->i_lock);
    inode_set_bytes(v_inode, bytes);
    spin_unlock(&v_inode->i_lock);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0) && !defined(NM_HAS_GETATTR_REQUEST_MASK)
static int nm_getattr(struct vfsmount *mnt, struct dentry *dentry, struct kstat *stat)
#else
static int nm_getattr(IDMAP_ARG const struct path *path, struct kstat *stat, u32 request_mask, unsigned int query_flags)
#endif
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0) || defined(NM_HAS_GETATTR_REQUEST_MASK)
    struct dentry *dentry = path->dentry;
#endif
    struct inode *v_inode = d_backing_inode(dentry);
    struct nm_inode_info *info = v_inode->i_private;
    struct inode *r_inode;
    bool immutable = nm_is_immutable_fs(v_inode->i_sb);
    int res = 0;

    if (unlikely(!info)) return -EIO;
    r_inode = info->r_inode;
    if (r_inode && (immutable || S_ISREG(v_inode->i_mode))) {
        nm_sync_inode_size(v_inode, r_inode);
        nm_sync_inode_bytes(v_inode, r_inode);
    }
    if (immutable || unlikely(!r_inode)) {
        generic_fillattr(IDMAP_CALL NM_FILLATTR_MASK v_inode, stat);
#if defined(EROFS_SUPER_MAGIC_V1) && BITS_PER_LONG == 64 && (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0) || defined(NM_HAS_GETATTR_REQUEST_MASK))
        if (v_inode->i_sb->s_magic == EROFS_SUPER_MAGIC_V1) {
            stat->attributes |= STATX_ATTR_IMMUTABLE;
            stat->attributes_mask |= (STATX_ATTR_IMMUTABLE | STATX_ATTR_COMPRESSED);
        }
#endif
        return 0;
    }

    if (r_inode->i_op->getattr) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0) && !defined(NM_HAS_GETATTR_REQUEST_MASK)
        res = r_inode->i_op->getattr(info->r_path.mnt, info->r_path.dentry, stat);
#else
        res = r_inode->i_op->getattr(IDMAP_PATH(info->r_path) &info->r_path, stat, request_mask, query_flags);
#endif
    } else {
        generic_fillattr(IDMAP_PATH(info->r_path) NM_FILLATTR_MASK r_inode, stat);
    }
    if (likely(res == 0)) {
        stat->ino = v_inode->i_ino;
        stat->dev = v_inode->i_sb->s_dev;
        stat->mode = nm_visible_mode(stat->mode);
    }
    return res;
}

static int nm_setattr(IDMAP_ARG struct dentry *dentry, struct iattr *attr)
{
    struct inode *v_inode = d_inode(dentry);
    struct nm_inode_info *info = v_inode->i_private;
    struct inode *r_inode;
    int err;

    if (unlikely(!info)) return -EIO;
    if (!info->r_path.dentry) return 0;

    r_inode = info->r_inode;
    inode_lock(r_inode);
    err = notify_change(IDMAP_CALL info->r_path.dentry, attr, NULL);
    inode_unlock(r_inode);

    if (likely(!err)) {
        if (attr->ia_valid & ATTR_SIZE) nm_sync_inode_size(v_inode, r_inode);
        if (attr->ia_valid & ATTR_MODE) v_inode->i_mode = nm_visible_mode(r_inode->i_mode);
        if (attr->ia_valid & ATTR_UID)  v_inode->i_uid = r_inode->i_uid;
        if (attr->ia_valid & ATTR_GID)  v_inode->i_gid = r_inode->i_gid;
        nm_sync_inode_times(v_inode, r_inode);
    }
    return err;
}

static const char *nm_get_link(struct dentry *dentry, struct inode *inode, struct delayed_call *done)
{
    struct nm_inode_info *info = READ_ONCE(inode->i_private);
    struct inode *real_inode;
    if (unlikely(!info || !info->r_path.dentry)) return ERR_PTR(-ECHILD);

    real_inode = info->r_inode;
    if (real_inode && real_inode->i_op->get_link)
        return real_inode->i_op->get_link(dentry ? info->r_path.dentry : NULL, real_inode, done);

    return ERR_PTR(-EINVAL);
}

/** Directory operations **/
static int nm_dir_iterate_dir(struct file *file, struct dir_context *ctx)
{
    struct nm_inode_info *info = READ_ONCE(file_inode(file)->i_private);
    struct file *real_file;
    struct nm_cursor_state st;

    if (unlikely(!info)) return -ENODEV;
    real_file = info->r_path.dentry ? file->private_data : NULL;
    st = BITS_PER_LONG == 64 && !real_file ? nm_cursor_unpack(file) : nm_cursor_get(file);
    if (unlikely(st.phase == NM_CURSOR_EOF)) return 0;
    return nm_iterate_view(file, ctx, real_file && !info->opaque ? real_file->f_op : NULL, info->node, real_file, &st,
                           current_fsuid().val, 0xFFFF, true);
}

static struct dentry *nm_dir_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
    struct nm_inode_info *info = dir->i_private;
    struct nm_rule_info rule_info;
    struct inode *r_dir;
    uid_t fsuid;
    bool found = false;

    if (unlikely(!info)) goto negative_dentry;
    fsuid = current_fsuid().val;
    rcu_read_lock();
    bool blocked = nm_is_uid_blocked_rcu(fsuid);
    struct nm_node *node = blocked ? NULL : nm_find_child(READ_ONCE(info->node), dentry->d_name.name, dentry->d_name.len);
    if (node) found = nm_resolve_rule_from_node(node, fsuid, &rule_info);
    rcu_read_unlock();
    if (unlikely(blocked)) goto negative_dentry;
    if (found) return nm_materialize_rule(dir, dentry, &rule_info, flags);

    if (info->opaque || !info->r_path.dentry)
        goto negative_dentry;
    r_dir = info->r_inode;
    if (!r_dir->i_op || !r_dir->i_op->lookup) return ERR_PTR(-EOPNOTSUPP);
    {
        struct dentry *backing;

        if (IS_ERR((backing = nm_lookup_one_len_unlocked(dentry->d_name.name, info->r_path.dentry, dentry->d_name.len))))
            return backing;
        if (d_is_negative(backing)) {
            dput(backing);
            goto negative_dentry;
        }
        if (nm_inode_is_virtual(d_inode(backing))) {
            dput(backing);
            return ERR_PTR(-ELOOP);
        }
        rule_info = (struct nm_rule_info){
            .r_path = { .mnt = info->r_path.mnt },
            .v_ino = d_inode(backing)->i_ino,
        };
        path_get(&rule_info.r_path);
        rule_info.r_path.dentry = backing;
        return nm_materialize_rule(dir, dentry, &rule_info, flags);
    }

negative_dentry:
    d_drop(dentry);
    return NULL;
}

/** xattr proxying **/
struct nm_xattr_proxy {
    struct xattr_handler fake;
    const struct xattr_handler *orig;
};

static int nm_xattr_get(const struct xattr_handler *handler, struct dentry *dentry, struct inode *inode, const char *name, void *buffer, size_t size FLAGS_ARG)
{
    struct nm_xattr_proxy *proxy = container_of(handler, struct nm_xattr_proxy, fake);
    if (nm_inode_is_virtual(inode)) {
        struct nm_inode_info *info = inode->i_private;
        if (unlikely(!info || !info->r_path.dentry)) return -ENODATA;
        return __vfs_getxattr(info->r_path.dentry, info->r_inode, xattr_full_name(handler, name), buffer, size FLAGS_VAL);
    }

    return proxy->orig->get(proxy->orig, dentry, inode, name, buffer, size FLAGS_VAL);
}

#ifdef NM_HAS_XATTR__GET
static int nm_xattr__get(const struct xattr_handler *handler, struct dentry *dentry,
                         struct inode *inode, const char *name, void *buffer, size_t size)
{
    struct nm_xattr_proxy *proxy = container_of(handler, struct nm_xattr_proxy, fake);
    if (nm_inode_is_virtual(inode)) {
        struct nm_inode_info *info = inode->i_private;
        if (unlikely(!info || !info->r_path.dentry)) return -ENODATA;
        return __vfs_getxattr(info->r_path.dentry, info->r_inode, xattr_full_name(handler, name), buffer, size);
    }

    if (proxy->orig->__get)
        return proxy->orig->__get(proxy->orig, dentry, inode, name, buffer, size);
    return proxy->orig->get(proxy->orig, dentry, inode, name, buffer, size);
}
#endif

static int nm_xattr_set(const struct xattr_handler *handler, IDMAP_ARG struct dentry *dentry,
                        struct inode *inode, const char *name, const void *buffer, size_t size, int flags)
{
    struct nm_xattr_proxy *proxy = container_of(handler, struct nm_xattr_proxy, fake);
    if (nm_inode_is_virtual(inode)) {
        struct nm_inode_info *info = inode->i_private;
        const char *full_name;

        if (unlikely(!info || !info->r_path.dentry)) return -ENODATA;
        if (sb_rdonly(info->r_inode->i_sb)) return -EROFS;
        full_name = xattr_full_name(handler, name);
        if (buffer)
            return vfs_setxattr(IDMAP_PATH(info->r_path) info->r_path.dentry, full_name, buffer, size, flags);
        return vfs_removexattr(IDMAP_PATH(info->r_path) info->r_path.dentry, full_name);
    }
    return proxy->orig->set(proxy->orig, IDMAP_CALL dentry, inode, name, buffer, size, flags);
}

/** Superblock hooks **/
static int nm_shutdown_sync_fs(struct super_block *sb, int wait)
{
    struct nm_sop *nm_sop = nm_get_nm_sop(smp_load_acquire(&sb->s_op));
    if (current->pid == 1) nm_shutdown_release();
    if (nm_sop && nm_sop->orig_sop && nm_sop->orig_sop->sync_fs)
        return nm_sop->orig_sop->sync_fs(sb, wait);
    return 0;
}

static int nm_encode_fh(struct inode *inode, __u32 *fh, int *max_len, struct inode *parent)
{
    struct nm_sop *nm_sop;
    if (nm_inode_is_virtual(inode)) return -ESTALE;
    nm_sop = nm_get_nm_sop(smp_load_acquire(&inode->i_sb->s_op));
    if (!nm_sop || !nm_sop->orig_export_op || !nm_sop->orig_export_op->encode_fh)
        return -EOPNOTSUPP;
    return nm_sop->orig_export_op->encode_fh(inode, fh, max_len, parent);
}

/** Dentry revalidation **/
static int nm_d_revalidate_wrapper(struct dentry *dentry, unsigned int flags)
{
    return nm_d_revalidate_common(d_inode(READ_ONCE(dentry->d_parent)), &dentry->d_name, dentry, flags);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
    #define nm_d_revalidate_fn nm_d_revalidate_common
#else
    #define nm_d_revalidate_fn nm_d_revalidate_wrapper
#endif

static const struct dentry_operations nm_dops = {
    .d_revalidate = nm_d_revalidate_fn,
    .d_weak_revalidate = nm_d_revalidate_wrapper,
};

/** Ops tables **/
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
static const struct file_operations nm_file_fops_mmap_prepare = {
    .owner = THIS_MODULE,
    .llseek = nm_llseek,
    .open = nm_open,
    .release = nm_release,
    .read_iter = nm_read_iter,
    .write_iter = nm_write_iter,
    .mmap_prepare = generic_file_mmap_prepare,
    .unlocked_ioctl = nm_unlocked_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = nm_compat_ioctl,
#endif
    .splice_read = nm_splice_read,
    .splice_write = nm_splice_write,
    .fsync = nm_fsync,
};
#endif

static const struct file_operations nm_file_fops = {
    .owner = THIS_MODULE,
    .llseek = nm_llseek,
    .open = nm_open,
    .release = nm_release,
    .read_iter = nm_read_iter,
    .write_iter = nm_write_iter,
    .mmap = generic_file_mmap,
    .unlocked_ioctl = nm_unlocked_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = nm_compat_ioctl,
#endif
    .splice_read = nm_splice_read,
    .splice_write = nm_splice_write,
    .fsync = nm_fsync,
};

static const struct inode_operations nm_file_iops = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
    .fileattr_get = nm_fileattr_get,
#endif
#if defined(CONFIG_FS_POSIX_ACL) && LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
    .get_inode_acl = nm_get_acl,
#elif defined(CONFIG_FS_POSIX_ACL)
    .get_acl = nm_get_acl,
#endif
    .getattr = nm_getattr,
    .setattr = nm_setattr,
    .listxattr = nm_listxattr,
    .get_link = nm_get_link,
};

static const struct file_operations nm_dir_fops = {
    .owner = THIS_MODULE,
    .open = nm_open,
    .release = nm_release,
    .llseek = nm_dir_llseek,
    .read = generic_read_dir,
    .iterate_shared = nm_dir_iterate_dir,
#if NM_HAS_ITERATE
    .iterate = nm_dir_iterate_dir,
#endif
};

static const struct inode_operations nm_dir_iops = {
    .lookup = nm_dir_lookup,
#if defined(CONFIG_FS_POSIX_ACL) && LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
    .get_inode_acl = nm_get_acl,
#elif defined(CONFIG_FS_POSIX_ACL)
    .get_acl = nm_get_acl,
#endif
    .getattr = nm_getattr,
    .setattr = nm_setattr,
    .listxattr = nm_listxattr,
};

/* --- Hijacking Management --- */

static void nm_install_export_hook(struct nm_sop *nm_sop)
{
    struct super_block *sb = nm_sop->sb;
    if (!sb->s_export_op || !sb->s_export_op->encode_fh || nm_sop->orig_export_op) return;
    nm_sop->orig_export_op = sb->s_export_op;
    nm_sop->fake_export_op = *sb->s_export_op;
    nm_sop->fake_export_op.encode_fh = nm_encode_fh;
    smp_store_release(&sb->s_export_op, &nm_sop->fake_export_op);
    nm_debug("export_ops hijacked for dev: 0x%x\n", sb->s_dev);
}

static int nm_hijack_superblock(struct super_block *sb, bool with_xattr)
{
    struct nm_sop *nm_sop = nm_get_nm_sop(smp_load_acquire(&sb->s_op));
    lockdep_assert_held(&nm_mutex);

    if (!nm_sop) {
        if (!with_xattr && (sb_rdonly(sb) || nm_is_pseudo_fs(sb))) return 0;
        bool kernfs = with_xattr && nm_is_kernfs(sb);
        if (kernfs) {
            list_for_each_entry(nm_sop, &nm_sb_list, list)
                if (nm_sop->sb == sb) return 0;
        }
        if (!(nm_sop = kzalloc(sizeof(*nm_sop), GFP_KERNEL))) return -ENOMEM;
        nm_sop->orig_sop = sb->s_op;
        nm_sop->sb = sb;
        if (!kernfs) {
            nm_sop->fake_sop = *sb->s_op;
            nm_sop->fake_sop.put_super = nm_hijacked_put_super;
            if (with_xattr) {
                nm_sop->fake_sop.drop_inode = nm_hijacked_drop_inode;
                nm_sop->fake_sop.evict_inode = nm_hijacked_evict_inode;
            }
            if (!sb_rdonly(sb) && !nm_is_pseudo_fs(sb))
                nm_sop->fake_sop.sync_fs = nm_shutdown_sync_fs;
            smp_store_release(&sb->s_op, &nm_sop->fake_sop);
            if (with_xattr) nm_install_export_hook(nm_sop);
        }
        list_add_tail_rcu(&nm_sop->list, &nm_sb_list);
        nm_debug("Superblock successfully hijacked for dev: 0x%x\n", sb->s_dev);
    } else if (!with_xattr || nm_sop->fake_xattr) {
        return 0;
    } else {
        WRITE_ONCE(nm_sop->fake_sop.drop_inode, nm_hijacked_drop_inode);
        WRITE_ONCE(nm_sop->fake_sop.evict_inode, nm_hijacked_evict_inode);
        nm_install_export_hook(nm_sop);
    }

    if (with_xattr && sb->s_xattr) {
        const struct xattr_handler **new_array;
        struct nm_xattr_proxy *proxies;
        int count = 0;

        while (sb->s_xattr[count]) count++;
        if (!(new_array = kmalloc((count + 1) * sizeof(void *) + (count * sizeof(*proxies)), GFP_KERNEL))) return -ENOMEM;
        proxies = (void *)(new_array + count + 1);
        new_array[count] = NULL;
        for (int i = 0; i < count; i++) {
            proxies[i].orig = sb->s_xattr[i];
            proxies[i].fake = *sb->s_xattr[i];
            if (proxies[i].fake.get) proxies[i].fake.get = nm_xattr_get;
#ifdef NM_HAS_XATTR__GET
            if (proxies[i].fake.__get) proxies[i].fake.__get = nm_xattr__get;
#endif
            if (proxies[i].fake.set) proxies[i].fake.set = nm_xattr_set;
            new_array[i] = &proxies[i].fake;
        }
        nm_sop->orig_xattr = (const struct xattr_handler **)sb->s_xattr;
        nm_sop->fake_xattr = new_array;
        smp_store_release((const struct xattr_handler ***)&sb->s_xattr, new_array);
        nm_debug("xattr handlers successfully hijacked for dev: 0x%x\n", sb->s_dev);
    }

    return 0;
}

static inline int nm_hijack_dir_ops(struct nm_node *node, struct inode *inode)
{
    const struct inode_operations *iop = smp_load_acquire(&inode->i_op);
    const struct file_operations *fop = smp_load_acquire(&inode->i_fop);
    struct nm_dir_ops *ops = nm_get_nm_iop(iop);
    int err;

    if (!ops) ops = nm_get_nm_fop(fop);
    if (ops) {
        struct nm_node *old = rcu_dereference_protected(ops->node, lockdep_is_held(&nm_mutex));
        if (old == node) return 0;
        if (old && !rcu_access_pointer(old->children) && !rcu_access_pointer(old->rules)) {
            atomic_inc(&node->refs);
            old = xchg(&ops->node, node);
            nm_node_put(old);
            return 0;
        }
        return -EBUSY;
    }
    bool iterate = fop && (fop->iterate_shared
#if NM_HAS_ITERATE
        || fop->iterate
#endif
    );

    if (!iop && !iterate) return -EOPNOTSUPP;
    if (!(ops = kmalloc(sizeof(*ops), GFP_KERNEL))) return -ENOMEM;
    if ((err = nm_hijack_superblock(inode->i_sb, true))) {
        kfree(ops);
        return err;
    }

    ops->orig_iop = iop;
    ops->orig_fop = fop;
    ops->orig_dops = NULL;
    ops->node = node;
    if (iop) {
        ops->fake_iop = *iop;
        ops->fake_iop.lookup = nm_hijacked_lookup;
        ops->fake_iop.unlink = nm_hijacked_unlink;
        ops->fake_iop.rename = nm_hijacked_rename;
        ops->fake_iop.rmdir  = nm_hijacked_rmdir;
        if (iop->link) ops->fake_iop.link = nm_hijacked_link;
    }
    if (fop) {
        ops->fake_fop = *fop;
        ops->fake_fop.owner = THIS_MODULE;
        if (iterate) ops->fake_fop.release = nm_hijacked_dir_release;
        if (iterate && fop->llseek) ops->fake_fop.llseek = nm_dir_llseek;
        if (fop->iterate_shared) ops->fake_fop.iterate_shared = nm_hijacked_iterate_dir;
#if NM_HAS_ITERATE
        if (fop->iterate) ops->fake_fop.iterate = nm_hijacked_iterate_dir;
#endif
    }
    atomic_inc(&node->refs);
    if (iop) smp_store_release(&inode->i_op, &ops->fake_iop);
    if (fop) smp_store_release(&inode->i_fop, &ops->fake_fop);

    nm_debug("Successfully hijacked VFS ops for parent dir (ino: %lu)\n", (unsigned long)inode->i_ino);
    return 0;
}

#define DCACHE_OPS (DCACHE_OP_HASH | DCACHE_OP_COMPARE | DCACHE_OP_DELETE | DCACHE_OP_PRUNE | DCACHE_OP_REAL)

static void nm_hijack_dentry_ops(struct inode *dir, struct dentry *dentry, bool injected)
{
    const struct dentry_operations *orig, *current_orig;
    struct nm_dir_ops *iop;
    typeof(dentry->d_flags) new_flags;

    if (unlikely(!dentry || !dir)) return;
    orig = READ_ONCE(dentry->d_op);
    if (orig == &nm_dops) return;
    iop = nm_get_nm_iop(smp_load_acquire(&dir->i_op));
    if (unlikely(!injected && !iop && orig) || nm_is_our_dops(iop, orig)) return;

    spin_lock(&dentry->d_lock);
    orig = dentry->d_op;
    if (nm_is_our_dops(iop, orig)) {
        spin_unlock(&dentry->d_lock);
        return;
    }

    if (injected || !orig) {
        new_flags = dentry->d_flags & ~DCACHE_OPS;
        new_flags |= (DCACHE_OP_REVALIDATE | DCACHE_OP_WEAK_REVALIDATE);
        dentry->d_op = &nm_dops;
        smp_store_release(&dentry->d_flags, new_flags);
    } else if (iop) {
        if (unlikely((current_orig = smp_load_acquire(&iop->orig_dops)) != orig)) {
            if (!current_orig && cmpxchg(&iop->orig_dops, NULL, NM_DOP_INITIALIZING) == NULL) {
                iop->fake_dops = *orig;
                iop->fake_dops.d_revalidate = nm_d_revalidate_fn;
                smp_store_release(&iop->orig_dops, orig);
            } else {
                while (smp_load_acquire(&iop->orig_dops) == NM_DOP_INITIALIZING) cpu_relax();
            }
        }
        new_flags = dentry->d_flags | DCACHE_OP_REVALIDATE;
        dentry->d_op = &iop->fake_dops;
        smp_store_release(&dentry->d_flags, new_flags);
    }

    spin_unlock(&dentry->d_lock);
}

static void nm_clear_dops_sb(struct super_block *sb)
{
    struct inode *inode;
    struct dentry *dentry;
    spin_lock(&sb->s_inode_list_lock);
    list_for_each_entry(inode, &sb->s_inodes, i_sb_list) {
        bool is_virtual = nm_inode_is_virtual(inode);
        spin_lock(&inode->i_lock);
        for_each_alias(dentry, inode) {
            const struct dentry_operations *dop, *orig = NULL;
            spin_lock(&dentry->d_lock);
            dop = dentry->d_op;
            if (dop && dop->d_revalidate == nm_d_revalidate_fn) {
                if (dop != &nm_dops)
                    orig = nm_get_orig_dops(container_of(dop, struct nm_dir_ops, fake_dops));
                if (orig) {
                    dentry->d_op = orig;
                    if (!orig->d_revalidate)
                        dentry->d_flags &= ~DCACHE_OP_REVALIDATE;
                } else {
                    dentry->d_op = NULL;
                    dentry->d_flags &= ~(DCACHE_OP_REVALIDATE | DCACHE_OP_WEAK_REVALIDATE |
                                         DCACHE_OPS | DCACHE_DONTCACHE);
                }
            }
            spin_unlock(&dentry->d_lock);

            if (is_virtual)
                d_drop(dentry);
        }
        spin_unlock(&inode->i_lock);
    }
    spin_unlock(&sb->s_inode_list_lock);
}

static void nm_sop_rcu_free(struct rcu_head *head)
{
    struct nm_sop *nm_sop = container_of(head, struct nm_sop, rcu);
    kfree(nm_sop->fake_xattr);
    kfree(nm_sop);
}

static void nm_unhook_superblock_locked(struct nm_sop *nm_sop)
{
    struct super_block *sb = nm_sop->sb;

    if (READ_ONCE(sb->s_op) == &nm_sop->fake_sop)
        smp_store_release(&sb->s_op, nm_sop->orig_sop);
    if (nm_sop->orig_export_op && READ_ONCE(sb->s_export_op) == &nm_sop->fake_export_op)
        smp_store_release(&sb->s_export_op, nm_sop->orig_export_op);
    if (nm_sop->fake_xattr && READ_ONCE(sb->s_xattr) == nm_sop->fake_xattr)
        smp_store_release((const struct xattr_handler ***)&sb->s_xattr, nm_sop->orig_xattr);
    list_del_rcu(&nm_sop->list);
    call_rcu(&nm_sop->rcu, nm_sop_rcu_free);
}

static void nm_restore_superblocks(void)
{
    struct nm_sop *nm_sop, *tmp;
    struct inode *inode;
    list_for_each_entry_safe(nm_sop, tmp, &nm_sb_list, list) {
        struct super_block *sb = nm_sop->sb;

        nm_clear_dops_sb(sb);
        shrink_dcache_sb(sb);
        spin_lock(&sb->s_inode_list_lock);
        list_for_each_entry(inode, &sb->s_inodes, i_sb_list)
            nm_destroy_hijacked_inode(inode);
        spin_unlock(&sb->s_inode_list_lock);
        nm_unhook_superblock_locked(nm_sop);
        nm_debug("Successfully cured superblock for dev: 0x%x\n", sb->s_dev);
    }
}

/*** Module Management ***/

/** Allocations **/
static struct nm_child_array *nm_alloc_child_array(int count)
{
    u16 slots = nm_child_slots_for(count);
    size_t sz = ALIGN(sizeof(struct nm_child_array) + slots * sizeof(u32), 8) + count * sizeof(struct nm_child);
    struct nm_child_array *array = kmalloc(sz, GFP_KERNEL);
    if (array) {
        array->count = count;
        array->bucket_slots = slots;
    }
    return array;
}

static struct nm_rule_array *nm_alloc_rule_array(int count)
{
    struct nm_rule_array *arr = kmalloc(sizeof(struct nm_rule_array) + count * sizeof(struct nm_rule), GFP_KERNEL);
    if (arr) arr->count = count;
    return arr;
}

static struct nm_node *nm_alloc_node(const char *path, u16 len, u32 hash)
{
    struct nm_node *node = kzalloc(sizeof(*node) + len + 1, GFP_KERNEL);
    if (!node) return ERR_PTR(-ENOMEM);

    atomic_set(&node->refs, 1);
    memcpy(node->path, path, len);
    node->path_len = len;
    node->path_hash = hash;
    node->v_ino = hash;
    return node;
}

/** Child array operations **/
static void nm_rebuild_children(struct nm_child_array *array, struct nm_child_array *old, struct nm_child extra, int skip)
{
    int count = old ? old->count : 0;
    struct nm_child *entries = nm_entries(array);
    u16 b;

    if (old && array->bucket_slots && array->bucket_slots == old->bucket_slots) {
        struct nm_child *src = nm_entries(old);
        u32 bucket = nm_child_bucket(array, extra.node ? extra.hash : src[skip].hash);
        int from = extra.node ? old->starts[bucket] : skip, to = from;
        int delta = array->count - count;

        for (b = 0; b < array->bucket_slots; b++)
            array->starts[b] = old->starts[b] + (b > bucket ? delta : 0);
        memcpy(entries, src, from * sizeof(*entries));
        if (extra.node) entries[to++] = extra;
        else from++;
        memcpy(entries + to, src + from, (count - from) * sizeof(*entries));
        return;
    }

    if (!array->bucket_slots) {
        int at = 0;
        for (int i = 0; i < count; i++)
            if (i != skip) entries[at++] = nm_entries(old)[i];
        if (extra.node) entries[at] = extra;
        return;
    }

    memset(array->starts, 0, array->bucket_slots * sizeof(u32));
    for (int i = 0; i < count; i++)
        if (i != skip) array->starts[nm_child_bucket(array, nm_entries(old)[i].hash)]++;
    if (extra.node) array->starts[nm_child_bucket(array, extra.hash)]++;

    for (b = 1; b < array->bucket_slots; b++)
        array->starts[b] += array->starts[b - 1];

    for (int i = count - 1; i >= 0; i--) {
        if (i == skip) continue;
        struct nm_child *child = &nm_entries(old)[i];
        entries[--array->starts[nm_child_bucket(array, child->hash)]] = *child;
    }
    if (extra.node)
        entries[--array->starts[nm_child_bucket(array, extra.hash)]] = extra;
}

enum { NM_FILTER_G = 1 << 0, NM_FILTER_U = 1 << 1, NM_EMIT_G = 1 << 2, NM_EMIT_U = 1 << 3 };

static inline u32 nm_adj_count(u32 packed, int bits, int delta)
{
    u32 g = NM_CNT_GLOBAL(packed), u = NM_CNT_UID(packed);
    if ((bits & 1) && g < 0xFFFFU) g += delta;
    if ((bits & 2) && u < 0xFFFFU) u += delta;
    return (u << 16) | g;
}

static int nm_readdir_work(struct nm_node *node, struct nm_rule_array *rules)
{
    int work = 0;
    for (int i = 0; rules && i < rules->count; i++) {
        struct nm_rule *rule = &rules->rules[i];
        int shift;
        if (!nm_rule_needs_readdir(node, rule)) continue;
        shift = (i == 0 && rules->uid_count != rules->count) ? 0 : 1;
        if (!(node->flags & NM_NODE_NATIVE_ABSENT)) work |= NM_FILTER_G << shift;
        if (!(rule->flags & NM_FLAG_WHITEOUT)) work |= NM_EMIT_G << shift;
    }
    return work;
}

static void nm_adjust_readdir_counts(struct nm_node *parent, struct nm_node *node, int work, int delta)
{
    if (work & (NM_FILTER_G | NM_FILTER_U)) {
        if (delta > 0) {
            u16 mask = parent->filter_counts ? parent->filter_mask : 0;
            WRITE_ONCE(parent->filter_mask, mask | nm_filter_bit(nm_node_name(node), node->name_len));
        }
        smp_store_release(&parent->filter_counts, nm_adj_count(parent->filter_counts, work, delta));
    }
    if (work & (NM_EMIT_G | NM_EMIT_U))
        smp_store_release(&parent->emit_counts, nm_adj_count(parent->emit_counts, work >> 2, delta));
}

static void nm_put_pinned_path_locked(struct nm_node *node)
{
    if (node->pinned_path.dentry) {
        struct path pinned = node->pinned_path;
        node->pinned_path = (struct path){ .mnt = NULL, .dentry = NULL };
        path_put(&pinned);
    }
}

static void nm_publish_child_view_locked(struct nm_node *node, struct nm_child_array *children)
{
    struct nm_child_array *old = rcu_dereference_protected(node->children, lockdep_is_held(&nm_mutex));
    rcu_assign_pointer(node->children, children);
    if (!children) {
        smp_store_release(&node->emit_counts, 0);
        smp_store_release(&node->filter_counts, 0);
        nm_put_pinned_path_locked(node);
    }
    if (old) kfree_rcu(old, rcu);
}

static void nm_drop_child_dentry(struct dentry *dir, const char *name, size_t len)
{
    struct dentry *d = nm_hash_and_lookup(dir, &(struct qstr)QSTR_INIT(name, len));
    if (d) { d_drop(d); dput(d); }
}

static int nm_inject_child_locked(struct nm_node *parent, struct nm_node *child_node, const char *name, size_t name_len, const struct path *path)
{
    struct nm_child_array *array, *old = rcu_dereference_protected(parent->children, lockdep_is_held(&nm_mutex));
    int count = old ? old->count : 0;

    if (unlikely(!name_len || name_len > NAME_MAX)) return -EINVAL;
    if (nm_find_child(parent, name, name_len)) return -EEXIST;
    child_node->name_len = name_len;
    struct nm_child child = { .node = child_node, .hash = nm_name_hash(name, name_len), .tag = nm_name_tag(name, name_len) };
    child_node->name_hash = (u16)child.hash;

    if (!(array = nm_alloc_child_array(count + 1))) return -ENOMEM;
    nm_rebuild_children(array, old, child, -1);

    WRITE_ONCE(child_node->parent, parent);
    atomic_inc(&parent->refs);
    int work = nm_readdir_work(child_node, rcu_dereference_protected(child_node->rules, lockdep_is_held(&nm_mutex)));
    nm_adjust_readdir_counts(parent, child_node, work, 1);
    nm_publish_child_view_locked(parent, array);
    if (path) {
        if (!parent->pinned_path.dentry && (!rcu_access_pointer(parent->rules) ||
            (nm_is_pseudo_fs(path->dentry->d_sb) && !nm_inode_is_virtual(d_inode(path->dentry))))) {
            parent->pinned_path = *path;
            path_get(path);
        }
        nm_drop_child_dentry(path->dentry, name, name_len);
    }
    return 0;
}

static struct nm_node *nm_delete_child_locked(struct nm_node *node, bool clear)
{
    struct nm_node *parent = node->parent;
    struct nm_child_array *old, *array = NULL;

    if (!parent) return NULL;
    if (!(old = rcu_dereference_protected(parent->children, lockdep_is_held(&nm_mutex)))) return parent;
    if (!clear) {
        int pos = 0, end = old->count;
        if (old->bucket_slots) {
            u32 bucket = nm_child_bucket(old, node->name_hash);
            pos = old->starts[bucket];
            end = old->starts[bucket + 1];
        }
        for (; pos < end && nm_entries(old)[pos].node != node; pos++) {}
        if (pos == end) return parent;
        if (old->count > 1) {
            if (!(array = nm_alloc_child_array(old->count - 1))) return ERR_PTR(-ENOMEM);
            nm_rebuild_children(array, old, (struct nm_child){0}, pos);
        }
    }
    nm_publish_child_view_locked(parent, array);
    if (array) {
        int work = nm_readdir_work(node, rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex)));
        nm_adjust_readdir_counts(parent, node, work, -1);
    }
    return parent;
}

/** Node / Rules array management **/

static struct nm_node *nm_find_node(const char *path, u16 len, u32 hash)
{
    struct nm_node *node;
    hash_for_each_possible(nm_nodes_ht, node, ht_node, hash) {
        if (node->path_hash == hash && node->path_len == len && !memcmp(node->path, path, len)) return node;
    }
    return NULL;
}

static void nm_resolve_anchor_locked(struct nm_node *node)
{
    struct path anchor;
    struct inode *inode;

    if (kern_path(node->path, LOOKUP_FOLLOW, &anchor)) return;
    inode = d_backing_inode(anchor.dentry);
    if (!S_ISDIR(inode->i_mode)) {
        path_put(&anchor);
        return;
    }

    node->v_ino = inode->i_ino;
    if (!nm_inode_is_virtual(inode)) node->flags |= NM_NODE_HAS_ANCHOR;
    d_drop(anchor.dentry);
    path_put(&anchor);
}

static struct nm_rule_array nm_virtual_parent_rules = {
    .count = 1,
    .rules = { { .flags = NM_FLAG_IS_DIR | NM_FLAG_VIRTUAL_DIR, .dtype = DT_DIR } },
};

static void nm_publish_rules_locked(struct nm_node *node, struct nm_rule_array *array, struct nm_rule_array *old)
{
    struct nm_node *parent = node->parent;
    int before = nm_readdir_work(node, old);
    int after = nm_readdir_work(node, array);

    if (parent) nm_adjust_readdir_counts(parent, node, after & ~before, 1);
    rcu_assign_pointer(node->rules, array);
    if (parent && parent->pinned_path.dentry && nm_is_pseudo_fs(parent->pinned_path.dentry->d_sb))
        nm_drop_child_dentry(parent->pinned_path.dentry, nm_node_name(node), node->name_len);
    if (parent) nm_adjust_readdir_counts(parent, node, before & ~after, -1);
    if (old && old != &nm_virtual_parent_rules) nm_retire_array_locked(old);
}

static void nm_retire_array_locked(struct nm_rule_array *arr)
{
    arr->next = nm_retired_arrays;
    nm_retired_arrays = arr;
    schedule_work(&nm_reclaim_work);
}

static void nm_retire_node_locked(struct nm_node *node)
{
    struct nm_rule_array *array = rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex));
    nm_put_pinned_path_locked(node);
    RCU_INIT_POINTER(node->rules, NULL);
    node->next = nm_retired_nodes;
    nm_retired_nodes = node;
    if (array && array != &nm_virtual_parent_rules) nm_retire_array_locked(array);
    else schedule_work(&nm_reclaim_work);
}

static int nm_unlink_branch_locked(struct nm_node *node, bool keep_anchor)
{
    struct nm_node *top = node, *parent;
    while ((parent = top->parent)) {
        struct nm_child_array *ch = rcu_dereference_protected(parent->children, lockdep_is_held(&nm_mutex));
        struct nm_rule_array *rules = rcu_dereference_protected(parent->rules, lockdep_is_held(&nm_mutex));
        if (!ch || ch->count != 1) break;
        if (rules) {
            int i;
            for (i = 0; i < rules->count; i++)
                if (!(rules->rules[i].flags & NM_FLAG_VIRTUAL_DIR)) break;
            if (i < rules->count) break;
        }
        top = parent;
    }
    parent = nm_delete_child_locked(top, false);
    if (IS_ERR(parent)) return PTR_ERR(parent);
    for (;;) {
        parent = node->parent;
        if (node != top) nm_publish_child_view_locked(parent, NULL);
        if (keep_anchor) {
            WRITE_ONCE(node->parent, NULL);
            nm_node_put(parent);
            keep_anchor = false;
        } else {
            hash_del(&node->ht_node);
            nm_retire_node_locked(node);
        }
        if (node == top) break;
        node = parent;
     }
    return 0;
}

static int nm_open_native_dir(const char *path, struct path *out)
{
    int err = kern_path(path, LOOKUP_FOLLOW, out);
    if (err) return err;
    struct inode *inode = d_backing_inode(out->dentry);
    if (inode && !nm_inode_is_virtual(inode) && S_ISDIR(inode->i_mode))
        return 0;
    path_put(out);
    return -ENOTDIR;
}

static int nm_revert_to_anchor_locked(struct nm_node *node, struct nm_rule_array *old)
{
    struct nm_child_array *ch;
    struct path anchor;
    int err;

    RCU_INIT_POINTER(node->rules, NULL);
    err = nm_open_native_dir(node->path, &anchor);
    rcu_assign_pointer(node->rules, old);
    if (err) return err;
    err = nm_hijack_dir_ops(node, d_backing_inode(anchor.dentry));
    if (!err) err = nm_unlink_branch_locked(node, true);
    if (err) {
        d_drop(anchor.dentry);
        path_put(&anchor);
        return err;
    }
    nm_publish_rules_locked(node, NULL, old);
    nm_put_pinned_path_locked(node);
    node->pinned_path = anchor;
    ch = rcu_dereference_protected(node->children, lockdep_is_held(&nm_mutex));
    for (int i = 0; i < ch->count; i++) {
        struct nm_node *child = nm_entries(ch)[i].node;
        nm_drop_child_dentry(anchor.dentry, nm_node_name(child), child->name_len);
    }
    return 0;
}

static void nm_rule_array_free(struct nm_rule_array *arr)
{
    for (int i = 0; i < arr->count; i++) {
        if (arr->rules[i].r_path.dentry) path_put(&arr->rules[i].r_path);
    }
    kfree(arr);
}

static void nm_reclaim(struct work_struct *work)
{
    struct nm_rule_array *arrays;
    struct nm_node *nodes;
    mutex_lock(&nm_mutex);
    arrays = nm_retired_arrays;
    nodes = nm_retired_nodes;
    nm_retired_arrays = NULL;
    nm_retired_nodes = NULL;
    mutex_unlock(&nm_mutex);
    if (!arrays && !nodes) return;

    synchronize_rcu();
    while (arrays) {
        struct nm_rule_array *arr = arrays;
        arrays = arr->next;
        nm_rule_array_free(arr);
    }
    while (nodes) {
        struct nm_node *node = nodes;
        nodes = node->next;
        nm_node_put(node);
    }
}

static void nm_shutdown_release(void)
{
    if (READ_ONCE(nm_shutdown_released)) return;
    WRITE_ONCE(nm_shutdown_released, true);
    nm_clear_state(NM_CLEAR_UIDS | NM_CLEAR_RULES);
    flush_work(&nm_reclaim_work);
}


/** Rule preparation (validate from userspace) **/
static int nm_unwrap_virtual_backing(struct path *path)
{
    struct inode *inode = d_backing_inode(path->dentry);
    struct nm_inode_info *info;
    struct path backing;

    if (!nm_inode_is_virtual(inode)) return 0;
    info = READ_ONCE(inode->i_private);
    if (!info || !info->r_path.dentry || !info->r_path.mnt) return -EINVAL;

    backing = info->r_path;
    path_get(&backing);
    path_put(path);
    *path = backing;
    return 0;
}

static int nm_prepare_rule(const char *r_path, u32 flags, unsigned int uid, unsigned int uid_end,
                           unsigned int deny_start, unsigned int deny_end, struct nm_rule *out)
{
    if (flags & ~(NM_FLAG_VIRTUAL_DIR | NM_FLAG_WHITEOUT | NM_FLAG_OPAQUE | NM_FLAG_NOFOLLOW)) return -EINVAL;
    if ((flags & NM_FLAG_WHITEOUT) && (flags & (NM_FLAG_VIRTUAL_DIR | NM_FLAG_OPAQUE))) return -EINVAL;
    bool backed = !(flags & (NM_FLAG_WHITEOUT | NM_FLAG_VIRTUAL_DIR));
    if ((flags & NM_FLAG_NOFOLLOW) && (!backed || (flags & NM_FLAG_OPAQUE))) return -EINVAL;
    if (backed && !r_path) return -EINVAL;

    memset(out, 0, sizeof(*out));
    out->flags = flags & ~NM_FLAG_NOFOLLOW;
    out->target_uid = uid;
    out->uid_end = uid_end;
    out->deny_start = deny_start;
    out->deny_end = deny_end;
    if (backed) {
        int err = kern_path(r_path, flags & NM_FLAG_NOFOLLOW ? 0 : LOOKUP_FOLLOW, &out->r_path);
        if (err) return err;
        err = nm_unwrap_virtual_backing(&out->r_path);
        if (err) {
            path_put(&out->r_path);
            return err;
        }
        struct inode *inode = d_backing_inode(out->r_path.dentry);
        if (!inode || nm_inode_is_virtual(inode) || (!S_ISDIR(inode->i_mode) && (flags & NM_FLAG_OPAQUE))) {
            path_put(&out->r_path);
            return -EINVAL;
        }
        if ((err = nm_hijack_superblock(out->r_path.dentry->d_sb, false))) {
            path_put(&out->r_path);
            return err;
        }
        out->dtype = nm_mode_to_dtype(inode->i_mode);
    } else if (flags & NM_FLAG_VIRTUAL_DIR) out->dtype = DT_DIR;
    if (out->dtype == DT_DIR) out->flags |= NM_FLAG_IS_DIR;
    return 0;
}

static inline void nm_copy_rule(struct nm_rule *dst, const struct nm_rule *src)
{
    *dst = *src;
    if (dst->r_path.dentry) path_get(&dst->r_path);
}

static void nm_prepare_native_child(struct nm_node *node, struct nm_node *parent_node, const struct path *parent, const char *name)
{
    if (rcu_access_pointer(parent_node->rules)) return;

    struct super_block *sb = parent->dentry->d_sb;
    bool native = nm_is_native_fs_supported(sb) && !IS_ENCRYPTED(d_backing_inode(parent->dentry));
    struct nm_rule_array *rules = rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex));
    bool is_reg = rules && rules->rules[0].dtype == DT_REG;
    struct path path;

    if (!native && (sb->s_magic != EXT4_SUPER_MAGIC || !is_reg)) return;

    int err = vfs_path_lookup(parent->dentry, parent->mnt, name, 0, &path);
    if (err) {
        if (native && err == -ENOENT) node->flags |= NM_NODE_NATIVE_ABSENT;
        return;
    }
    if (is_reg) {
        struct inode *inode = d_backing_inode(path.dentry);
        if (path.dentry->d_parent == parent->dentry && S_ISREG(inode->i_mode) && inode->i_nlink == 1) {
            node->v_ino = inode->i_ino;
            if (native) node->flags |= NM_NODE_NATIVE_FILE;
        }
    }
    path_put(&path);
}

/** Virtual topology generation **/
static int nm_generate_virtual_topology(struct nm_node *target, unsigned int uid)
{
    struct nm_node *child = target, *parent;
    struct hlist_node *h_tmp;
    int len = target->path_len, err = 0;
    HLIST_HEAD(pending);

    while (len > 1) {
        int slash = len - 1;
        while (slash > 0 && target->path[slash] != '/') slash--;
        int parent_len = slash ? slash : 1;
        const char *name = child->path + slash + 1;
        int name_len = len - slash - 1;
        u32 hash = nm_name_hash(target->path, parent_len);

        if ((parent = nm_find_node(target->path, parent_len, hash))) {
            struct nm_rule_array *prules = rcu_dereference_protected(parent->rules, lockdep_is_held(&nm_mutex));
            if (!prules) {
                if (!parent->pinned_path.dentry) { err = -ENOENT; break; }
                nm_prepare_native_child(child, parent, &parent->pinned_path, name);
                if (!(err = nm_hijack_dir_ops(parent, d_backing_inode(parent->pinned_path.dentry))))
                    err = nm_inject_child_locked(parent, child, name, name_len, &parent->pinned_path);
                break;
            }

            struct nm_rule *rule = nm_select_rule(parent, uid);
            struct path anchor;
            bool have_anchor = false, parent_is_dir = !!(parent->flags & NM_NODE_HAS_ANCHOR);

            for (int i = 0; !parent_is_dir && i < prules->count; i++)
                if (prules->rules[i].flags & NM_FLAG_IS_DIR) parent_is_dir = true;
            if ((rule && !(rule->flags & NM_FLAG_IS_DIR)) || !parent_is_dir) { err = -ENOTDIR; break; }

            have_anchor = (parent->flags & NM_NODE_HAS_ANCHOR) && !nm_open_native_dir(parent->path, &anchor);
            if (have_anchor && (err = nm_hijack_dir_ops(parent, d_backing_inode(anchor.dentry)))) {
                path_put(&anchor);
                break;
            }

            err = nm_inject_child_locked(parent, child, name, name_len, have_anchor ? &anchor : NULL);
            if (have_anchor) path_put(&anchor);
            break;
        }

        char saved = target->path[parent_len];
        target->path[parent_len] = '\0';
        struct path path;
        int found = kern_path(target->path, LOOKUP_FOLLOW, &path);
        target->path[parent_len] = saved;
        if (!found) {
            struct inode *inode = d_backing_inode(path.dentry);
            struct nm_node *anchor = NULL;
            bool virtual = inode->i_op == &nm_dir_iops;
            bool anchor_fresh = false;
            if (!S_ISDIR(inode->i_mode)) {
                err = -ENOTDIR;
            } else if (virtual) {
                struct nm_inode_info *pinfo = READ_ONCE(inode->i_private);
                anchor = pinfo ? pinfo->node : NULL;
                if (anchor) atomic_inc(&anchor->refs);
                else err = -EOPNOTSUPP;
            } else {
                struct nm_dir_ops *ops = nm_get_dir_ops(inode);
                anchor = ops ? rcu_dereference_protected(ops->node, lockdep_is_held(&nm_mutex)) : NULL;
                if (anchor && (rcu_access_pointer(anchor->children) || rcu_access_pointer(anchor->rules))) {
                    atomic_inc(&anchor->refs);
                } else {
                    anchor = nm_alloc_node(target->path, parent_len, hash);
                    if (IS_ERR(anchor)) {
                        err = PTR_ERR(anchor);
                        anchor = NULL;
                    } else {
                        anchor->v_ino = inode->i_ino;
                        anchor->flags = NM_NODE_HAS_ANCHOR;
                        anchor_fresh = true;
                    }
                }
            }
            if (!err && !virtual) {
                nm_prepare_native_child(child, anchor, &path, name);
                err = nm_hijack_dir_ops(anchor, inode);
            }
            if (!err && !(err = nm_inject_child_locked(anchor, child, name, name_len, &path)) && anchor_fresh)
                hash_add(nm_nodes_ht, &anchor->ht_node, anchor->path_hash);
            if (anchor && (!anchor_fresh || err)) nm_node_put(anchor);
            path_put(&path);
            break;
        }

        parent = nm_alloc_node(target->path, parent_len, hash);
        if (IS_ERR(parent)) { err = PTR_ERR(parent); break; }
        RCU_INIT_POINTER(parent->rules, &nm_virtual_parent_rules);

        hlist_add_head(&parent->ht_node, &pending);
        err = nm_inject_child_locked(parent, child, name, name_len, NULL);
        if (err) break;
        child = parent;
        len = parent_len;
    }

    hlist_for_each_entry_safe(parent, h_tmp, &pending, ht_node) {
        hlist_del(&parent->ht_node);
        if (!err) hash_add(nm_nodes_ht, &parent->ht_node, parent->path_hash);
        else {
            nm_delete_child_locked(parent, false);
            nm_publish_child_view_locked(parent, NULL);
            nm_retire_node_locked(parent);
        }
    }
    return err;
}

/*** Rule Operations ***/

static int nm_add_rule_locked(const char *v_path, const char *r_path, u16 v_len, u16 r_len, u32 flags,
                              unsigned int uid, unsigned int uid_end, unsigned int deny_start, unsigned int deny_end)
{
    struct nm_rule new_rule;
    struct nm_node *node;
    struct nm_rule_array *old, *array;
    int pos = 0, count, new_count, err = 0, j = 0;
    bool fresh, attach_parent, replace = false;

    if (READ_ONCE(nm_shutdown_released))
        return -ESHUTDOWN;

    while (v_len > 1 && v_path[v_len - 1] == '/') v_len--;
    if (v_len <= 1 || v_path[0] != '/' || uid > uid_end) return -EINVAL;
    for (u16 i = 1; i < v_len; i++) {
        u16 start = i;
        while (i < v_len && v_path[i] != '/') {
            if (!v_path[i]) return -EINVAL;
            i++;
        }
        u16 len = i - start;
        if (!len || (len <= 2 && v_path[start] == '.' && (len == 1 || v_path[start + 1] == '.'))) return -EINVAL;
    }

    if (deny_start || deny_end) {
        if (!deny_start || !deny_end) return -EINVAL;
        if (deny_start > deny_end) { unsigned int t = deny_start; deny_start = deny_end; deny_end = t; }
        if (deny_start < uid || deny_end > uid_end) return -EINVAL;
    }
    if (!uid && uid_end == UINT_MAX && !deny_start && !deny_end) uid_end = 0;

    char *r_buf = NULL;
    if (r_path && r_len && !(r_buf = kmemdup_nul(r_path, r_len, GFP_KERNEL))) return -ENOMEM;

    err = nm_prepare_rule(r_buf, flags, uid, uid_end, deny_start, deny_end, &new_rule);
    kfree(r_buf);
    if (err) return err;

    u32 hash = nm_name_hash(v_path, v_len);
    fresh = !(node = nm_find_node(v_path, v_len, hash));
    if (fresh && IS_ERR((node = nm_alloc_node(v_path, v_len, hash)))) {
        err = PTR_ERR(node);
        goto out_rule;
    }

    if (fresh && (new_rule.flags & NM_FLAG_IS_DIR))
        nm_resolve_anchor_locked(node);

    old = rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex));
    attach_parent = !old;
    count = old ? old->count : 0;

    if (uid == 0 && uid_end == 0) {
        replace = count && old->uid_count != count;
    } else {
        while (pos < count && (old->rules[pos].target_uid < uid || (old->rules[pos].target_uid == uid && old->rules[pos].uid_end < uid_end))) pos++;
        replace = pos < count && old->rules[pos].target_uid == uid && old->rules[pos].uid_end == uid_end;
        if (!replace && old) {
            for (int i = count - old->uid_count; i < count; i++) {
                if (nm_rules_overlap(&old->rules[i], &new_rule)) { err = -EEXIST; goto out_node; }
            }
        }
    }

    new_count = count + !replace;
    if (!(array = nm_alloc_rule_array(new_count))) {
        err = -ENOMEM;
        goto out_node;
    }

    for (int i = 0; i < pos; i++, j++) nm_copy_rule(&array->rules[j], &old->rules[i]);
    array->rules[j++] = new_rule;
    for (int i = pos + replace; i < count; i++, j++) nm_copy_rule(&array->rules[j], &old->rules[i]);
    array->uid_count = new_count - (!array->rules[0].target_uid && !array->rules[0].uid_end);

    if (attach_parent) {
        rcu_assign_pointer(node->rules, array);
        if ((err = nm_generate_virtual_topology(node, uid))) {
            if (fresh) {
                nm_delete_child_locked(node, false);
                nm_retire_node_locked(node);
            } else {
                RCU_INIT_POINTER(node->rules, NULL);
                nm_retire_array_locked(array);
            }
            return err;
        }
        if (fresh) hash_add(nm_nodes_ht, &node->ht_node, node->path_hash);
    } else {
        nm_publish_rules_locked(node, array, old);
    }

    return 0;

out_node: if (fresh) kfree(node);
out_rule: if (new_rule.r_path.dentry) path_put(&new_rule.r_path);
          return err;
}

static int nm_del_rule_locked(const char *path, u16 len, unsigned int uid,
                              unsigned int uid_end, unsigned int deny_start, unsigned int deny_end)
{
    struct nm_node *node;
    struct nm_rule_array *old, *array;
    int pos = 0, new_count;
    bool stub_virtual = false;

    while (len > 1 && path[len - 1] == '/') len--;
    if (!uid && uid_end == UINT_MAX && !deny_start && !deny_end) uid_end = 0;
    if (!(node = nm_find_node(path, len, nm_name_hash(path, len))) || !(old = rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex)))) return 0;
    while (pos < old->count &&
           (old->rules[pos].target_uid != uid || old->rules[pos].uid_end != uid_end ||
            old->rules[pos].deny_start != deny_start || old->rules[pos].deny_end != deny_end)) pos++;
    if (pos == old->count) return 0;

    if (rcu_access_pointer(node->children) && ((old->rules[pos].flags & NM_FLAG_IS_DIR) || !pos || old->uid_count == old->count)) {
        if (old->rules[pos].flags & NM_FLAG_VIRTUAL_DIR) return 0;
        if (old->count == 1 && (node->flags & NM_NODE_HAS_ANCHOR))
            return nm_revert_to_anchor_locked(node, old);
        if (!old->uid_count) {
            nm_publish_rules_locked(node, &nm_virtual_parent_rules, old);
            return 0;
        }
        stub_virtual = true;
    }

    if (!stub_virtual && old->count == 1)
        return nm_unlink_branch_locked(node, false);

    new_count = stub_virtual ? old->count : old->count - 1;

    if (!(array = nm_alloc_rule_array(new_count))) return -ENOMEM;

    for (int i = 0; i < pos; i++) nm_copy_rule(&array->rules[i], &old->rules[i]);
    if (stub_virtual)
        array->rules[pos] = (struct nm_rule){
            .target_uid = uid, .uid_end = uid_end,
            .deny_start = deny_start, .deny_end = deny_end,
            .flags = NM_FLAG_IS_DIR | NM_FLAG_VIRTUAL_DIR, .dtype = DT_DIR,
        };
    for (int i = pos + 1, j = pos + stub_virtual; i < old->count; i++, j++) nm_copy_rule(&array->rules[j], &old->rules[i]);
    array->uid_count = new_count - (!array->rules[0].target_uid && !array->rules[0].uid_end);

    nm_publish_rules_locked(node, array, old);
    return 0;
}

static int nm_reply_buf(struct nm_req *req, void __user *ubuf, const void *src, u32 len)
{
    req->out_len = len;
    if (!len) return 0;
    if (!ubuf || req->buf_cap < len) return -ENOSPC;
    return copy_to_user(ubuf, src, len) ? -EFAULT : 0;
}

static void *nm_copy_req_in(const struct nm_req *req, void __user *ubuf, int *err)
{
    void *kbuf;
    if (!ubuf || req->in_len > NM_MAX_IO_BYTES) { *err = -EINVAL; return NULL; }
    if (!(kbuf = kvmalloc(req->in_len, GFP_KERNEL))) { *err = -ENOMEM; return NULL; }
    if (copy_from_user(kbuf, ubuf, req->in_len)) { kvfree(kbuf); *err = -EFAULT; return NULL; }
    return kbuf;
}

static int nm_list_rules(struct nm_req *req, void __user *ubuf)
{
    size_t cap = ubuf ? min_t(size_t, req->buf_cap, NM_MAX_IO_BYTES) : 0;
    char *kbuf = cap ? kvmalloc(cap, GFP_KERNEL) : NULL;
    char *path_buf = kmalloc(PATH_MAX, GFP_KERNEL);
    size_t used = 0;
    int status = 0;
    u32 bkt;

    if (!path_buf || (cap && !kbuf)) { status = -ENOMEM; goto out; }

    mutex_lock(&nm_mutex);
    for (bkt = 0; bkt < HASH_SIZE(nm_nodes_ht); bkt++) {
        struct nm_node *node;
        hlist_for_each_entry(node, &nm_nodes_ht[bkt], ht_node) {
            struct nm_rule_array *rules = rcu_dereference_protected(node->rules, lockdep_is_held(&nm_mutex));
            if (!rules) continue;
            for (int i = 0; i < rules->count; i++) {
                struct nm_rule *r = &rules->rules[i];
                char *p = NULL;
                u32 r_len = 0;
                size_t rec_len;

                if (r->r_path.dentry) {
                    p = d_path(&r->r_path, path_buf, PATH_MAX);
                    if (IS_ERR(p)) { status = PTR_ERR(p); mutex_unlock(&nm_mutex); goto out; }
                    r_len = strnlen(p, path_buf + PATH_MAX - p);
                }
                rec_len = sizeof(struct nm_rule_hdr) + node->path_len + r_len;
                if (used > NM_MAX_IO_BYTES - rec_len) { status = -E2BIG; mutex_unlock(&nm_mutex); goto out; }
                if (used <= cap && rec_len <= cap - used) {
                    struct nm_rule_hdr h = {
                        .flags = r->flags, .uid = r->target_uid, .uid_end = r->uid_end,
                        .deny_start = r->deny_start, .deny_end = r->deny_end,
                        .r_len = r_len, .v_len = node->path_len,
                    };
                    memcpy(kbuf + used, &h, sizeof(h));
                    memcpy(kbuf + used + sizeof(h), node->path, node->path_len);
                    if (r_len) memcpy(kbuf + used + sizeof(h) + node->path_len, p, r_len);
                }
                used += rec_len;
            }
        }
    }
    mutex_unlock(&nm_mutex);
    status = nm_reply_buf(req, ubuf, kbuf, (u32)used);
out:
    kfree(path_buf);
    kvfree(kbuf);
    return status;
}

static void nm_clear_state(int clear_flags)
{
    mutex_lock(&nm_mutex);
    if (clear_flags & NM_CLEAR_UIDS) {
        struct nm_uid_array *old = rcu_dereference_protected(nm_uids, lockdep_is_held(&nm_mutex));
        RCU_INIT_POINTER(nm_uids, NULL);
        if (old) kfree_rcu(old, rcu);
    }
    if (clear_flags & NM_CLEAR_RULES) {
        struct nm_node *node;
        struct hlist_node *tmp;
        int bkt;
        hash_for_each_safe(nm_nodes_ht, bkt, tmp, node, ht_node) {
            nm_publish_child_view_locked(node, NULL);
            hash_del(&node->ht_node);
            nm_retire_node_locked(node);
        }
    }
    if (clear_flags & NM_CLEAR_EXIT) nm_restore_superblocks();
    mutex_unlock(&nm_mutex);
}

/*** UIDs Array RCU Management ***/

static bool nm_uid_in_list(const u32 *list, int count, uid_t uid)
{
    for (int i = 0; i < count; i++)
        if (list[i] == uid) return true;
    return false;
}

static int nm_uids_mutate_locked(u32 *uids, int n, bool add)
{
    struct nm_uid_array *old = rcu_dereference_protected(nm_uids, lockdep_is_held(&nm_mutex));
    struct nm_uid_array *new_arr = NULL;
    int old_count = old ? old->count : 0, delta = 0, new_count, err = 0;

    if (!add && !old) return -ENOENT;
    for (int i = 0; i < n; i++) {
        bool hit = old && nm_uid_array_has(old, uids[i]);
        if (hit == add || nm_uid_in_list(uids, delta, uids[i]))
            err = add ? -EEXIST : -ENOENT;
        else
            uids[delta++] = uids[i];
    }
    if (!delta) return err;
    new_count = add ? old_count + delta : old_count - delta;

    if (new_count > 0) {
        if (!(new_arr = kmalloc(sizeof(*new_arr) + new_count * sizeof(uid_t), GFP_KERNEL)))
            return -ENOMEM;
        new_arr->count = new_count;
        int dst = 0;
        for (int i = 0; i < old_count; i++) {
            if (!add && nm_uid_in_list(uids, delta, old->uids[i])) continue;
            new_arr->uids[dst++] = old->uids[i];
        }
        if (add) {
            for (int i = 0; i < delta; i++) {
                int j = dst++;
                for (; j > 0 && new_arr->uids[j - 1] > uids[i]; j--) new_arr->uids[j] = new_arr->uids[j - 1];
                new_arr->uids[j] = uids[i];
            }
        }
    }

    rcu_assign_pointer(nm_uids, new_arr);
    if (old) kfree_rcu(old, rcu);
    return err;
}

static int nm_list_uids(struct nm_req *req, void __user *ubuf)
{
    struct nm_uid_array *arr;
    u32 *kbuf = NULL;
    size_t needed = 0;
    int status = 0;

    mutex_lock(&nm_mutex);
    if ((arr = rcu_dereference_protected(nm_uids, lockdep_is_held(&nm_mutex))))
        needed = (size_t)arr->count * sizeof(u32);
    if (needed > NM_MAX_IO_BYTES) status = -E2BIG;
    else if (needed <= req->buf_cap && ubuf && needed) {
        if (!(kbuf = kvmalloc(needed, GFP_KERNEL))) status = -ENOMEM;
        else memcpy(kbuf, arr->uids, needed);
    }
    mutex_unlock(&nm_mutex);

    if (!status) status = nm_reply_buf(req, ubuf, kbuf, (u32)needed);
    kvfree(kbuf);
    return status;
}

/*** Request Communication API ***/

static int nm_process_req(unsigned long user_addr)
{
    void __user *uptr = (void __user *)user_addr;
    void __user *ubuf;
    struct nm_req req;
    int ret = 0;

    BUILD_BUG_ON(sizeof(struct nm_req) != 40);

    if (copy_from_user(&req, uptr, sizeof(req)) || req.magic != NM_REQ_MAGIC)
        return -EFAULT;

    ubuf = (void __user *)(unsigned long)req.buf_ptr;
    req.status = 0;
    req.out_len = 0;

    switch (req.cmd) {
        case NM_CMD_GET_VERSION:
            req.status = nm_reply_buf(&req, ubuf, NOMOUNT_VERSION, strlen(NOMOUNT_VERSION));
            break;

        case NM_CMD_ADD_RULE:
        case NM_CMD_DEL_RULE: {
            char *kbuf;
            size_t off = 0;
            if (!req.in_len) break;
            if (!(kbuf = nm_copy_req_in(&req, ubuf, &req.status))) break;
            mutex_lock(&nm_mutex);
            while (off < req.in_len) {
                int err;
                if (req.cmd == NM_CMD_ADD_RULE) {
                    struct nm_rule_hdr h;
                    if (req.in_len - off < sizeof(h)) { if (!req.status) req.status = -EINVAL; break; }
                    memcpy(&h, kbuf + off, sizeof(h));
                    if (unlikely(!h.v_len || h.v_len >= PATH_MAX || h.r_len >= PATH_MAX) ||
                        (size_t)h.v_len + h.r_len > req.in_len - off - sizeof(h)) {
                        if (!req.status) req.status = -EINVAL;
                        break;
                    }
                    off += sizeof(h);
                    err = nm_add_rule_locked(kbuf + off, kbuf + off + h.v_len, h.v_len, h.r_len,
                                             h.flags, h.uid, h.uid_end, h.deny_start, h.deny_end);
                    if (!req.status) req.status = err;
                    off += (size_t)h.v_len + h.r_len;
                } else {
                    struct nm_del_hdr h;
                    if (req.in_len - off < sizeof(h)) { if (!req.status) req.status = -EINVAL; break; }
                    memcpy(&h, kbuf + off, sizeof(h));
                    if (unlikely(!h.v_len || h.v_len >= PATH_MAX) || h.v_len > req.in_len - off - sizeof(h)) {
                        if (!req.status) req.status = -EINVAL;
                        break;
                    }
                    off += sizeof(h);
                    err = nm_del_rule_locked(kbuf + off, h.v_len, h.uid, h.uid_end, h.deny_start, h.deny_end);
                    if (!req.status) req.status = err;
                    off += h.v_len;
                }
            }
            mutex_unlock(&nm_mutex);
            req.out_len = off;
            kvfree(kbuf);
            break;
        }

        case NM_CMD_ADD_UID:
        case NM_CMD_DEL_UID: {
            u32 *uids;
            if (!req.in_len || (req.in_len & (sizeof(u32) - 1))) { req.status = -EINVAL; break; }
            if (!(uids = nm_copy_req_in(&req, ubuf, &req.status))) break;
            mutex_lock(&nm_mutex);
            req.status = nm_uids_mutate_locked(uids, req.in_len / sizeof(u32), req.cmd == NM_CMD_ADD_UID);
            mutex_unlock(&nm_mutex);
            kvfree(uids);
            break;
        }

        case NM_CMD_BLOCK_ISOLATED_UIDS:
            WRITE_ONCE(nm_block_isolated_uids, req.flags != 0);
            break;

        case NM_CMD_GET_ISOLATED_STATE: {
            char state[2] = { READ_ONCE(nm_block_isolated_uids) ? '1' : '0', '\n' };
            req.status = nm_reply_buf(&req, ubuf, state, sizeof(state));
            break;
        }

        case NM_CMD_CLEAR_ALL:
        case NM_CMD_CLEAR_UIDS:
        case NM_CMD_CLEAR_RULES:
            nm_clear_state((req.cmd == NM_CMD_CLEAR_ALL) ? (NM_CLEAR_UIDS | NM_CLEAR_RULES) :
                           (req.cmd == NM_CMD_CLEAR_UIDS) ? NM_CLEAR_UIDS : NM_CLEAR_RULES);
            break;

        case NM_CMD_GET_LIST:
            req.status = nm_list_rules(&req, ubuf);
            break;

        case NM_CMD_GET_UIDS:
            req.status = nm_list_uids(&req, ubuf);
            break;

        default:
            req.status = -EOPNOTSUPP;
            break;
    }

    if (copy_to_user(uptr, &req, sizeof(req)))
        ret = -EFAULT;
    return ret;
}

static int nm_key_preparse(struct key_preparsed_payload *prep)
{
    unsigned long user_addr = 0;
    if (!capable(CAP_SYS_ADMIN)) return -ENODEV;
    if (prep->datalen == 8) user_addr = *(u64 *)prep->data;
    else if (prep->datalen == 4) user_addr = *(u32 *)prep->data;
    else return -ENODEV;
    if (user_addr) nm_process_req(user_addr);
    return -ENODEV;
}

static int dummy_key_instantiate(struct key *key, struct key_preparsed_payload *prep) { return -EINVAL; }
static void dummy_key_free_preparse(struct key_preparsed_payload *prep) { }

static struct key_type nm_key_type = {
    .name = "nomount",
    .preparse = nm_key_preparse,
    .free_preparse = dummy_key_free_preparse,
    .instantiate = dummy_key_instantiate,
};

static int __init nomount_init(void)
{
    int ret;

    get_random_bytes(&nm_name_salt, sizeof(nm_name_salt));
    ret = register_key_type(&nm_key_type);
    if (ret)
        nm_err("Failed to register key type (err: %d)\n", ret);
    else
        nm_info("Loaded successfully\n");
    return ret;
}

static void __exit nomount_exit(void)
{
    unregister_key_type(&nm_key_type);
    nm_clear_state(NM_CLEAR_UIDS | NM_CLEAR_RULES | NM_CLEAR_EXIT);
    flush_work(&nm_reclaim_work);
    do {
        rcu_barrier();
    } while (atomic_read(&nm_pending_node_rcu));
    nm_info("Unloaded successfully\n");
}

MODULE_LICENSE("GPL");
MODULE_VERSION(NOMOUNT_VERSION);
MODULE_AUTHOR("maxsteeel");
MODULE_DESCRIPTION("NoMount Path Redirection VFS Subsystem");

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
MODULE_IMPORT_NS("VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
MODULE_IMPORT_NS("ANDROID_GKI_VFS_EXPORT_ONLY");
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
MODULE_IMPORT_NS(ANDROID_GKI_VFS_EXPORT_ONLY);
#endif

fs_initcall(nomount_init);
module_exit(nomount_exit);
