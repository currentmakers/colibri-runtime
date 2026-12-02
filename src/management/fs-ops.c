#include <string.h>
#include <zephyr/devicetree.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/fs/fs.h>
#include <mgmt/mcumgr/util/zcbor_bulk.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include "colibri/management.h"

/*
 * Directory listing, delete and reformat for the two littlefs mounts
 * (/mcu, /carrier). None of this exists in Zephyr's fs_mgmt group (upload/
 * download/stat/hash only) or in the mcumgr CLI, so it's a small custom
 * group, same shape as src/management/eeprom.c.
 */

#define FS_OPS_PATH_MAX CONFIG_MCUMGR_GRP_FS_PATH_LEN
#define FS_OPS_MOUNT_MAX 16

/* Cap entries per response so a listing reply stays inside one SMP/UART MTU
 * frame; callers page through a directory with repeated "start" values. */
#define FS_OPS_MAX_ENTRIES 6

FS_FSTAB_DECLARE_ENTRY(DT_NODELABEL(lfs_mcu));
FS_FSTAB_DECLARE_ENTRY(DT_NODELABEL(lfs_carrier));

static int fs_ops_handler_ls(struct smp_streamer* ctxt);
static int fs_ops_handler_rm(struct smp_streamer* ctxt);
static int fs_ops_handler_format(struct smp_streamer* ctxt);

static const struct mgmt_handler fs_ops_handlers[] = {
    [0] = {.mh_read = fs_ops_handler_ls, .mh_write = NULL},
    [1] = {.mh_read = NULL, .mh_write = fs_ops_handler_rm},
    [2] = {.mh_read = NULL, .mh_write = fs_ops_handler_format},
};

static struct mgmt_group fs_ops_group = {
    .mg_handlers = fs_ops_handlers,
    .mg_handlers_count = ARRAY_SIZE(fs_ops_handlers),
    .mg_group_id = FS_OPS_MANAGEMENT_GROUP_ID,
};

void fs_ops_management_initialize(void)
{
    mgmt_register_group(&fs_ops_group);
}

/* Only the two mounts we actually have; also keeps "format" from ever being
 * pointed at an arbitrary path. */
static struct fs_mount_t* fs_ops_find_mount(const char* mount_path)
{
    if (strcmp(mount_path, "/mcu") == 0)
    {
        return &FS_FSTAB_ENTRY(DT_NODELABEL(lfs_mcu));
    }
    if (strcmp(mount_path, "/carrier") == 0)
    {
        return &FS_FSTAB_ENTRY(DT_NODELABEL(lfs_carrier));
    }
    return NULL;
}

static int fs_ops_handler_ls(struct smp_streamer* ctxt)
{
    zcbor_state_t* zsd = ctxt->reader->zs;
    zcbor_state_t* zse = ctxt->writer->zs;

    struct zcbor_string path_str = {0};
    int64_t start = 0;
    bool ok;
    size_t decoded;

    struct zcbor_map_decode_key_val decode[] = {
        ZCBOR_MAP_DECODE_KEY_DECODER("path", zcbor_tstr_decode, &path_str),
        ZCBOR_MAP_DECODE_KEY_DECODER("start", zcbor_int64_decode, &start),
    };
    ok = zcbor_map_decode_bulk(zsd, decode, ARRAY_SIZE(decode), &decoded) == 0;

    char path[FS_OPS_PATH_MAX + 1];
    if (!ok || path_str.len == 0 || path_str.len > sizeof(path) - 1 || start < 0)
    {
        return MGMT_ERR_EINVAL;
    }
    memcpy(path, path_str.value, path_str.len);
    path[path_str.len] = '\0';

    struct fs_dir_t dir;
    fs_dir_t_init(&dir);
    int rc = fs_opendir(&dir, path);
    if (rc != 0)
    {
        return zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, rc) ? 0 : MGMT_ERR_ENOMEM;
    }

    /* Skip to the requested page. Running off the end here just means an
     * empty page, not an error. */
    struct fs_dirent entry;
    for (int64_t i = 0; i < start; i++)
    {
        rc = fs_readdir(&dir, &entry);
        if (rc != 0 || entry.name[0] == '\0')
        {
            break;
        }
    }

    ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, 0);
    ok = ok && zcbor_tstr_put_lit(zse, "entries") &&
         zcbor_list_start_encode(zse, FS_OPS_MAX_ENTRIES);

    int count = 0;
    while (ok && count < FS_OPS_MAX_ENTRIES)
    {
        rc = fs_readdir(&dir, &entry);
        if (rc != 0 || entry.name[0] == '\0')
        {
            break;
        }
        ok = zcbor_map_start_encode(zse, 3) &&
             zcbor_tstr_put_lit(zse, "name") &&
             zcbor_tstr_encode_ptr(zse, entry.name, strlen(entry.name)) &&
             zcbor_tstr_put_lit(zse, "size") && zcbor_uint64_put(zse, entry.size) &&
             zcbor_tstr_put_lit(zse, "dir") &&
             zcbor_bool_put(zse, entry.type == FS_DIR_ENTRY_DIR) &&
             zcbor_map_end_encode(zse, 3);
        count++;
    }
    ok = ok && zcbor_list_end_encode(zse, FS_OPS_MAX_ENTRIES);

    /* One more read tells us whether there's a further page to fetch. */
    bool more = false;
    if (ok && count == FS_OPS_MAX_ENTRIES)
    {
        rc = fs_readdir(&dir, &entry);
        more = (rc == 0 && entry.name[0] != '\0');
    }
    ok = ok && zcbor_tstr_put_lit(zse, "more") && zcbor_bool_put(zse, more);

    fs_closedir(&dir);

    if (!ok)
    {
        return MGMT_ERR_ENOMEM;
    }
    return 0;
}

static int fs_ops_handler_rm(struct smp_streamer* ctxt)
{
    zcbor_state_t* zsd = ctxt->reader->zs;
    zcbor_state_t* zse = ctxt->writer->zs;

    struct zcbor_string path_str = {0};
    bool ok;
    size_t decoded;

    struct zcbor_map_decode_key_val decode[] = {
        ZCBOR_MAP_DECODE_KEY_DECODER("path", zcbor_tstr_decode, &path_str),
    };
    ok = zcbor_map_decode_bulk(zsd, decode, ARRAY_SIZE(decode), &decoded) == 0;

    char path[FS_OPS_PATH_MAX + 1];
    if (!ok || path_str.len == 0 || path_str.len > sizeof(path) - 1)
    {
        return MGMT_ERR_EINVAL;
    }
    memcpy(path, path_str.value, path_str.len);
    path[path_str.len] = '\0';

    int rc = fs_unlink(path);

    ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, rc);
    return ok ? 0 : MGMT_ERR_ENOMEM;
}

static int fs_ops_handler_format(struct smp_streamer* ctxt)
{
    zcbor_state_t* zsd = ctxt->reader->zs;
    zcbor_state_t* zse = ctxt->writer->zs;

    struct zcbor_string mount_str = {0};
    bool ok;
    size_t decoded;

    struct zcbor_map_decode_key_val decode[] = {
        ZCBOR_MAP_DECODE_KEY_DECODER("mount", zcbor_tstr_decode, &mount_str),
    };
    ok = zcbor_map_decode_bulk(zsd, decode, ARRAY_SIZE(decode), &decoded) == 0;

    char mount_path[FS_OPS_MOUNT_MAX + 1];
    if (!ok || mount_str.len == 0 || mount_str.len > sizeof(mount_path) - 1)
    {
        return MGMT_ERR_EINVAL;
    }
    memcpy(mount_path, mount_str.value, mount_str.len);
    mount_path[mount_str.len] = '\0';

    struct fs_mount_t* mp = fs_ops_find_mount(mount_path);
    if (mp == NULL)
    {
        return MGMT_ERR_EINVAL;
    }

    /* Unmounted already (e.g. failed a prior automount) is fine; any other
     * failure here means the reformat below would be operating under a
     * mount we can't trust the state of. */
    int rc = fs_unmount(mp);
    if (rc != 0 && rc != -EINVAL)
    {
        ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, rc);
        return ok ? 0 : MGMT_ERR_ENOMEM;
    }

    rc = fs_mkfs(FS_LITTLEFS, (uintptr_t)mp->storage_dev, NULL, 0);
    if (rc != 0)
    {
        ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, rc);
        return ok ? 0 : MGMT_ERR_ENOMEM;
    }

    rc = fs_mount(mp);

    ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, rc);
    return ok ? 0 : MGMT_ERR_ENOMEM;
}
