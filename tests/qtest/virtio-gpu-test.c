/*
 * QTest testcase for virtio-gpu
 *
 * Exercises the control queue protocol of the 2D and OpenGL virtio-gpu
 * devices.  The same sequences run against the C and the Rust
 * implementation, so they document the expected responses of both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "libqos/libqos-pc.h"
#include "libqos/virtio-pci.h"
#include "libqos/virtio.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "standard-headers/linux/virtio_gpu.h"
#include "standard-headers/linux/virtio_pci.h"

#define GPU_TIMEOUT_US  (10 * 1000 * 1000)
#define GPU_RES_WIDTH   64
#define GPU_RES_HEIGHT  64
#define GPU_RES_SIZE    (GPU_RES_WIDTH * GPU_RES_HEIGHT * 4)

typedef struct GPUTest {
    QOSState *qs;
    QVirtioPCIDevice *dev;
    QVirtQueue *vq;
    QVirtQueue *cvq;
    uint64_t features;
} GPUTest;

static void gpu_test_start(GPUTest *t, const char *device,
                           const char *extra_args)
{
    QPCIAddress addr = { .devfn = QPCI_DEVFN(4, 0) };
    uint64_t features;

    t->qs = qtest_pc_boot("-vga none -device %s,id=gpu0,addr=04.0 %s",
                          device, extra_args);
    t->dev = virtio_pci_new(t->qs->pcibus, &addr);
    g_assert_nonnull(t->dev);

    qvirtio_pci_device_enable(t->dev);
    qvirtio_start_device(&t->dev->vdev);

    features = qvirtio_get_features(&t->dev->vdev);
    features &= ~(QVIRTIO_F_BAD_FEATURE |
                  (1ULL << VIRTIO_RING_F_INDIRECT_DESC) |
                  (1ULL << VIRTIO_RING_F_EVENT_IDX));
    t->features = features;
    qvirtio_set_features(&t->dev->vdev, features);

    t->vq = qvirtqueue_setup(&t->dev->vdev, &t->qs->alloc, 0);
    t->cvq = qvirtqueue_setup(&t->dev->vdev, &t->qs->alloc, 1);
    qvirtio_set_driver_ok(&t->dev->vdev);
}

static void gpu_test_stop(GPUTest *t)
{
    qvirtio_pci_device_disable(t->dev);
    g_free(t->dev->pdev);
    g_free(t->dev);
    qtest_shutdown(t->qs);
}

/*
 * Send one command on a queue and wait for its completion.
 * Returns the length the device wrote into the response buffer.
 */
static uint32_t gpu_cmd_vq(GPUTest *t, QVirtQueue *vq, const void *req,
                           size_t req_len, void *resp, size_t resp_len)
{
    QTestState *qts = t->qs->qts;
    uint64_t req_addr = guest_alloc(&t->qs->alloc, req_len);
    uint64_t resp_addr = resp_len ? guest_alloc(&t->qs->alloc, resp_len) : 0;
    uint32_t head, used_len = 0;

    qtest_memwrite(qts, req_addr, req, req_len);
    if (resp_len) {
        qtest_memset(qts, resp_addr, 0, resp_len);
    }

    head = qvirtqueue_add(qts, vq, req_addr, req_len, false, resp_len != 0);
    if (resp_len) {
        qvirtqueue_add(qts, vq, resp_addr, resp_len, true, false);
    }
    qvirtqueue_kick(qts, &t->dev->vdev, vq, head);
    qvirtio_wait_used_elem(qts, &t->dev->vdev, vq, head, &used_len,
                           GPU_TIMEOUT_US);
    if (resp_len) {
        qtest_memread(qts, resp_addr, resp, MIN(resp_len, used_len));
    }

    qvirtqueue_reset_pool(vq);
    guest_free(&t->qs->alloc, req_addr);
    if (resp_addr) {
        guest_free(&t->qs->alloc, resp_addr);
    }

    return used_len;
}

static uint32_t gpu_cmd(GPUTest *t, const void *req, size_t req_len,
                        void *resp, size_t resp_len)
{
    return gpu_cmd_vq(t, t->vq, req, req_len, resp, resp_len);
}

/* Cursor queue commands are completed without a response payload. */
static void gpu_cursor_cmd(GPUTest *t, const void *req, size_t req_len)
{
    g_assert_cmpuint(gpu_cmd_vq(t, t->cvq, req, req_len, NULL, 0), ==, 0);
}

static void gpu_cmd_nodata(GPUTest *t, void *req, size_t req_len,
                           uint32_t expected)
{
    struct virtio_gpu_ctrl_hdr resp;

    gpu_cmd(t, req, req_len, &resp, sizeof(resp));
    g_assert_cmphex(le32_to_cpu(resp.type), ==, expected);
}

static void gpu_req_init(struct virtio_gpu_ctrl_hdr *hdr, uint32_t type)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->type = cpu_to_le32(type);
}

static void run_2d(GPUTest *t)
{
    struct virtio_gpu_ctrl_hdr req;
    struct virtio_gpu_resp_display_info info;
    struct virtio_gpu_cmd_get_edid edid_req;
    struct virtio_gpu_resp_edid edid;
    struct virtio_gpu_resource_create_2d c2d;
    struct virtio_gpu_resource_create_blob cblob;
    struct {
        struct virtio_gpu_resource_attach_backing att;
        struct virtio_gpu_mem_entry entry;
    } att;
    struct virtio_gpu_transfer_to_host_2d t2d;
    struct virtio_gpu_set_scanout ss;
    struct virtio_gpu_resource_flush flush;
    struct virtio_gpu_resource_unref unref;
    struct virtio_gpu_update_cursor cur;
    uint64_t backing;
    uint32_t len;

    /* One scanout with the default 1280x800 resolution. */
    g_assert_cmpuint(qvirtio_config_readl(&t->dev->vdev,
                                          offsetof(struct virtio_gpu_config,
                                                   num_scanouts)), ==, 1);

    gpu_req_init(&req, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    len = gpu_cmd(t, &req, sizeof(req), &info, sizeof(info));
    g_assert_cmphex(le32_to_cpu(info.hdr.type), ==,
                    VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    g_assert_cmpuint(len, ==, sizeof(info));
    g_assert_cmpuint(le32_to_cpu(info.pmodes[0].enabled), ==, 1);
    g_assert_cmpuint(le32_to_cpu(info.pmodes[0].r.width), ==, 1280);
    g_assert_cmpuint(le32_to_cpu(info.pmodes[0].r.height), ==, 800);

    memset(&edid_req, 0, sizeof(edid_req));
    gpu_req_init(&edid_req.hdr, VIRTIO_GPU_CMD_GET_EDID);
    len = gpu_cmd(t, &edid_req, sizeof(edid_req), &edid, sizeof(edid));
    g_assert_cmphex(le32_to_cpu(edid.hdr.type), ==, VIRTIO_GPU_RESP_OK_EDID);
    g_assert_cmpuint(len, ==, sizeof(edid));
    g_assert_cmpuint(le32_to_cpu(edid.size), >, 0);
    g_assert_cmpuint(le32_to_cpu(edid.size), <=, sizeof(edid.edid));

    /* Asking for an EDID of a scanout that does not exist must fail. */
    edid_req.scanout = cpu_to_le32(VIRTIO_GPU_MAX_SCANOUTS);
    gpu_cmd_nodata(t, &edid_req, sizeof(edid_req),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    /* Blob commands are rejected unless the device was started with blob=on. */
    memset(&cblob, 0, sizeof(cblob));
    gpu_req_init(&cblob.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
    cblob.resource_id = cpu_to_le32(7);
    cblob.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
    cblob.size = cpu_to_le64(GPU_RES_SIZE);
    gpu_cmd_nodata(t, &cblob, sizeof(cblob),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    memset(&c2d, 0, sizeof(c2d));
    gpu_req_init(&c2d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c2d.resource_id = cpu_to_le32(1);
    c2d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    c2d.width = cpu_to_le32(GPU_RES_WIDTH);
    c2d.height = cpu_to_le32(GPU_RES_HEIGHT);
    gpu_cmd_nodata(t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    /* Duplicate ids, id 0 and unknown formats are rejected. */
    gpu_cmd_nodata(t, &c2d, sizeof(c2d),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    c2d.resource_id = cpu_to_le32(0);
    gpu_cmd_nodata(t, &c2d, sizeof(c2d),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    c2d.resource_id = cpu_to_le32(2);
    c2d.format = cpu_to_le32(0);
    gpu_cmd_nodata(t, &c2d, sizeof(c2d),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    backing = guest_alloc(&t->qs->alloc, GPU_RES_SIZE);
    memset(&att, 0, sizeof(att));
    gpu_req_init(&att.att.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    att.att.resource_id = cpu_to_le32(1);
    att.att.nr_entries = cpu_to_le32(1);
    att.entry.addr = cpu_to_le64(backing);
    att.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(t, &att, sizeof(att), VIRTIO_GPU_RESP_OK_NODATA);

    /* Backing for a resource that does not exist. */
    att.att.resource_id = cpu_to_le32(99);
    gpu_cmd_nodata(t, &att, sizeof(att),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);
    att.att.resource_id = cpu_to_le32(1);

    memset(&t2d, 0, sizeof(t2d));
    gpu_req_init(&t2d.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    t2d.r.width = cpu_to_le32(GPU_RES_WIDTH);
    t2d.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    t2d.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &t2d, sizeof(t2d), VIRTIO_GPU_RESP_OK_NODATA);

    t2d.resource_id = cpu_to_le32(99);
    gpu_cmd_nodata(t, &t2d, sizeof(t2d),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);
    t2d.resource_id = cpu_to_le32(1);

    memset(&ss, 0, sizeof(ss));
    gpu_req_init(&ss.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    ss.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ss.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ss.scanout_id = cpu_to_le32(0);
    ss.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &ss, sizeof(ss), VIRTIO_GPU_RESP_OK_NODATA);

    /* Illegal scanout ids, unknown resources and tiny rectangles fail. */
    ss.scanout_id = cpu_to_le32(VIRTIO_GPU_MAX_SCANOUTS);
    gpu_cmd_nodata(t, &ss, sizeof(ss),
                   VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID);
    ss.scanout_id = cpu_to_le32(0);

    ss.resource_id = cpu_to_le32(99);
    gpu_cmd_nodata(t, &ss, sizeof(ss),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);
    ss.resource_id = cpu_to_le32(1);

    ss.r.width = cpu_to_le32(8);
    gpu_cmd_nodata(t, &ss, sizeof(ss),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
    ss.r.width = cpu_to_le32(GPU_RES_WIDTH);

    memset(&flush, 0, sizeof(flush));
    gpu_req_init(&flush.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    flush.r.width = cpu_to_le32(GPU_RES_WIDTH);
    flush.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    flush.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &flush, sizeof(flush), VIRTIO_GPU_RESP_OK_NODATA);

    /*
     * The cursor queue takes UPDATE_CURSOR and MOVE_CURSOR commands and
     * completes them without a response payload.  A resource that is not
     * 64x64 is ignored as a cursor image.
     */
    memset(&cur, 0, sizeof(cur));
    gpu_req_init(&cur.hdr, VIRTIO_GPU_CMD_UPDATE_CURSOR);
    cur.pos.scanout_id = cpu_to_le32(0);
    cur.resource_id = cpu_to_le32(1);
    gpu_cursor_cmd(t, &cur, sizeof(cur));

    memset(&cur, 0, sizeof(cur));
    gpu_req_init(&cur.hdr, VIRTIO_GPU_CMD_MOVE_CURSOR);
    cur.pos.scanout_id = cpu_to_le32(0);
    cur.pos.x = cpu_to_le32(32);
    cur.pos.y = cpu_to_le32(16);
    gpu_cursor_cmd(t, &cur, sizeof(cur));

    memset(&c2d, 0, sizeof(c2d));
    gpu_req_init(&c2d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c2d.resource_id = cpu_to_le32(3);
    c2d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    c2d.width = cpu_to_le32(GPU_RES_WIDTH / 2);
    c2d.height = cpu_to_le32(GPU_RES_HEIGHT / 2);
    gpu_cmd_nodata(t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&cur, 0, sizeof(cur));
    gpu_req_init(&cur.hdr, VIRTIO_GPU_CMD_UPDATE_CURSOR);
    cur.pos.scanout_id = cpu_to_le32(0);
    cur.resource_id = cpu_to_le32(3);
    gpu_cursor_cmd(t, &cur, sizeof(cur));

    /* Switching the scanout off keeps working. */
    ss.resource_id = cpu_to_le32(0);
    gpu_cmd_nodata(t, &ss, sizeof(ss), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&unref, 0, sizeof(unref));
    gpu_req_init(&unref.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    unref.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    /* The resource is gone now. */
    gpu_cmd_nodata(t, &unref, sizeof(unref),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    unref.resource_id = cpu_to_le32(3);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    guest_free(&t->qs->alloc, backing);
}

static void test_2d_pci(void)
{
    GPUTest t;

    gpu_test_start(&t, "virtio-gpu-pci", "");
    run_2d(&t);
    gpu_test_stop(&t);
}

/*
 * Check that the shared memory BAR and its capability exist.
 */
static void gpu_check_hostmem_bar(GPUTest *t, uint32_t size)
{
    unsigned cap = qpci_config_readb(t->dev->pdev, 0x34) & ~3;
    bool found = false;

    while (cap) {
        if (qpci_config_readb(t->dev->pdev, cap) == 0x09) {
            unsigned cfg_type = qpci_config_readb(t->dev->pdev, cap + 3);

            if (cfg_type == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG) {
                g_assert_cmpuint(qpci_config_readb(t->dev->pdev, cap + 4),
                                 ==, 4);
                g_assert_cmpuint(qpci_config_readl(t->dev->pdev, cap + 12),
                                 ==, size);
                found = true;
            }
        }
        cap = qpci_config_readb(t->dev->pdev, cap + 1) & ~3;
    }

    g_assert_true(found);
}

static void test_hostmem(void)
{
    GPUTest t;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    gpu_test_start(&t, "virtio-gpu-pci",
                   "-global virtio-gpu-device.hostmem=1M");
    gpu_check_hostmem_bar(&t, 1 * MiB);
    gpu_test_stop(&t);

    if (!qtest_has_device("virtio-vga")) {
        return;
    }

    gpu_test_start(&t, "virtio-vga",
                   "-global virtio-gpu-device.hostmem=2M");
    gpu_check_hostmem_bar(&t, 2 * MiB);
    gpu_test_stop(&t);
}

static void test_2d_vga(void)
{
    GPUTest t;

    if (!qtest_has_device("virtio-vga")) {
        g_test_skip("virtio-vga is not available");
        return;
    }

    gpu_test_start(&t, "virtio-vga", "");
    run_2d(&t);
    gpu_test_stop(&t);
}

static void test_max_hostmem(void)
{
    GPUTest t;
    struct virtio_gpu_resource_create_2d c2d;
    struct virtio_gpu_resource_unref unref;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    /* The default budget is 256 MiB; make it small enough to reach. */
    gpu_test_start(&t, "virtio-gpu-pci",
                   "-global virtio-gpu-device.max_hostmem=16384");

    memset(&c2d, 0, sizeof(c2d));
    gpu_req_init(&c2d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c2d.resource_id = cpu_to_le32(1);
    c2d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);

    /* An image of exactly the budget does not fit, the check is strict. */
    c2d.width = cpu_to_le32(64);
    c2d.height = cpu_to_le32(64);
    gpu_cmd_nodata(&t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY);

    /* A smaller image fits and consumes part of the budget. */
    c2d.width = cpu_to_le32(63);
    gpu_cmd_nodata(&t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    c2d.resource_id = cpu_to_le32(2);
    c2d.width = cpu_to_le32(1);
    c2d.height = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    /* The remaining budget is too small for another image. */
    c2d.resource_id = cpu_to_le32(3);
    c2d.width = cpu_to_le32(16);
    c2d.height = cpu_to_le32(16);
    gpu_cmd_nodata(&t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY);

    /* Releasing a resource returns its memory to the budget. */
    memset(&unref, 0, sizeof(unref));
    gpu_req_init(&unref.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    unref.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    c2d.resource_id = cpu_to_le32(3);
    gpu_cmd_nodata(&t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    unref.resource_id = cpu_to_le32(2);
    gpu_cmd_nodata(&t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);
    unref.resource_id = cpu_to_le32(3);
    gpu_cmd_nodata(&t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    gpu_test_stop(&t);
}

#define GPU_BLOB_ARGS \
    "-m 64M -object memory-backend-memfd,id=mem,size=64M " \
    "-numa node,memdev=mem"

static void run_blob(GPUTest *t)
{
    struct {
        struct virtio_gpu_resource_create_blob cb;
        struct virtio_gpu_mem_entry entry;
    } blob;
    struct virtio_gpu_resource_create_2d c2d;
    struct {
        struct virtio_gpu_resource_attach_backing att;
        struct virtio_gpu_mem_entry entry;
    } att;
    struct virtio_gpu_set_scanout_blob ssb;
    struct virtio_gpu_set_scanout ss;
    struct virtio_gpu_transfer_to_host_2d t2d;
    struct virtio_gpu_resource_flush flush;
    struct virtio_gpu_resource_unref unref;
    uint64_t backing;

    g_assert_true(t->features & (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB));

    backing = guest_alloc(&t->qs->alloc, GPU_RES_SIZE);

    /* Create a blob and attach its backing in one command. */
    memset(&blob, 0, sizeof(blob));
    gpu_req_init(&blob.cb.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
    blob.cb.resource_id = cpu_to_le32(1);
    blob.cb.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
    blob.cb.nr_entries = cpu_to_le32(1);
    blob.cb.size = cpu_to_le64(GPU_RES_SIZE);
    blob.entry.addr = cpu_to_le64(backing);
    blob.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(t, &blob, sizeof(blob), VIRTIO_GPU_RESP_OK_NODATA);

    /* Id 0, duplicate ids and unsupported memory types are rejected. */
    blob.cb.resource_id = cpu_to_le32(0);
    gpu_cmd_nodata(t, &blob, sizeof(blob),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);
    blob.cb.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &blob, sizeof(blob),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);
    blob.cb.resource_id = cpu_to_le32(2);
    blob.cb.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_HOST3D);
    blob.cb.nr_entries = cpu_to_le32(0);
    gpu_cmd_nodata(t, &blob.cb, sizeof(blob.cb),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    memset(&ssb, 0, sizeof(ssb));
    gpu_req_init(&ssb.hdr, VIRTIO_GPU_CMD_SET_SCANOUT_BLOB);
    ssb.scanout_id = cpu_to_le32(0);
    ssb.resource_id = cpu_to_le32(1);
    ssb.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ssb.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ssb.width = cpu_to_le32(GPU_RES_WIDTH);
    ssb.height = cpu_to_le32(GPU_RES_HEIGHT);
    ssb.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    ssb.strides[0] = cpu_to_le32(GPU_RES_WIDTH * 4);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb), VIRTIO_GPU_RESP_OK_NODATA);

    /* Illegal scanout ids, formats, rectangles and strides are rejected. */
    ssb.scanout_id = cpu_to_le32(VIRTIO_GPU_MAX_SCANOUTS);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID);
    ssb.scanout_id = cpu_to_le32(0);
    ssb.format = cpu_to_le32(0);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
    ssb.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    ssb.r.width = cpu_to_le32(8);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
    ssb.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ssb.strides[0] = cpu_to_le32(GPU_RES_WIDTH * 4 - 4);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
    ssb.strides[0] = cpu_to_le32(GPU_RES_WIDTH * 4);

    /* The non-blob commands do not accept blobs. */
    memset(&ss, 0, sizeof(ss));
    gpu_req_init(&ss.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    ss.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ss.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ss.scanout_id = cpu_to_le32(0);
    ss.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &ss, sizeof(ss),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    memset(&t2d, 0, sizeof(t2d));
    gpu_req_init(&t2d.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    t2d.r.width = cpu_to_le32(GPU_RES_WIDTH);
    t2d.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    t2d.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &t2d, sizeof(t2d),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    /* A flush has to touch a scanout that shows the blob. */
    memset(&flush, 0, sizeof(flush));
    gpu_req_init(&flush.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    flush.r.width = cpu_to_le32(GPU_RES_WIDTH);
    flush.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    flush.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &flush, sizeof(flush), VIRTIO_GPU_RESP_OK_NODATA);

    flush.r.x = cpu_to_le32(2 * GPU_RES_WIDTH);
    gpu_cmd_nodata(t, &flush, sizeof(flush),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    /* A 2D resource cannot be shown with SET_SCANOUT_BLOB. */
    memset(&c2d, 0, sizeof(c2d));
    gpu_req_init(&c2d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c2d.resource_id = cpu_to_le32(3);
    c2d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    c2d.width = cpu_to_le32(GPU_RES_WIDTH);
    c2d.height = cpu_to_le32(GPU_RES_HEIGHT);
    gpu_cmd_nodata(t, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    ssb.resource_id = cpu_to_le32(3);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    /* A blob created without entries can be attached later. */
    memset(&blob.cb, 0, sizeof(blob.cb));
    gpu_req_init(&blob.cb.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
    blob.cb.resource_id = cpu_to_le32(4);
    blob.cb.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
    blob.cb.size = cpu_to_le64(GPU_RES_SIZE);
    gpu_cmd_nodata(t, &blob.cb, sizeof(blob.cb), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&att, 0, sizeof(att));
    gpu_req_init(&att.att.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    att.att.resource_id = cpu_to_le32(4);
    att.att.nr_entries = cpu_to_le32(1);
    att.entry.addr = cpu_to_le64(backing);
    att.entry.length = cpu_to_le32(16);
    gpu_cmd_nodata(t, &att, sizeof(att),
                   VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);

    att.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(t, &att, sizeof(att), VIRTIO_GPU_RESP_OK_NODATA);

    ssb.resource_id = cpu_to_le32(4);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb), VIRTIO_GPU_RESP_OK_NODATA);

    /*
     * A blob may span several guest ranges.  The device cannot hand such a
     * blob to the display directly and maps it with udmabuf instead.
     */
    {
        struct {
            struct virtio_gpu_resource_create_blob cb;
            struct virtio_gpu_mem_entry entries[2];
        } blob2;

        memset(&blob2, 0, sizeof(blob2));
        gpu_req_init(&blob2.cb.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
        blob2.cb.resource_id = cpu_to_le32(5);
        blob2.cb.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
        blob2.cb.nr_entries = cpu_to_le32(2);
        blob2.cb.size = cpu_to_le64(GPU_RES_SIZE);
        blob2.entries[0].addr = cpu_to_le64(backing);
        blob2.entries[0].length = cpu_to_le32(GPU_RES_SIZE / 2);
        blob2.entries[1].addr = cpu_to_le64(backing + GPU_RES_SIZE / 2);
        blob2.entries[1].length = cpu_to_le32(GPU_RES_SIZE / 2);
        gpu_cmd_nodata(t, &blob2, sizeof(blob2), VIRTIO_GPU_RESP_OK_NODATA);

        ssb.resource_id = cpu_to_le32(5);
        gpu_cmd_nodata(t, &ssb, sizeof(ssb), VIRTIO_GPU_RESP_OK_NODATA);
    }

    memset(&unref, 0, sizeof(unref));
    gpu_req_init(&unref.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    unref.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);
    unref.resource_id = cpu_to_le32(3);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);
    unref.resource_id = cpu_to_le32(4);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);
    unref.resource_id = cpu_to_le32(5);
    gpu_cmd_nodata(t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    ssb.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(t, &ssb, sizeof(ssb),
                   VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID);

    guest_free(&t->qs->alloc, backing);
}

static void test_blob_pci(void)
{
    GPUTest t;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    gpu_test_start(&t, "virtio-gpu-pci,blob=on", GPU_BLOB_ARGS);
    run_blob(&t);
    gpu_test_stop(&t);
}

static void test_gl(void)
{
    GPUTest t;
    struct virtio_gpu_ctrl_hdr req;
    struct virtio_gpu_get_capset_info gci;
    struct virtio_gpu_resp_capset_info rci;
    struct virtio_gpu_get_capset gc;
    struct virtio_gpu_ctx_create cc;
    struct virtio_gpu_resource_create_3d c3d;
    struct {
        struct virtio_gpu_resource_attach_backing att;
        struct virtio_gpu_mem_entry entry;
    } att;
    struct virtio_gpu_ctx_resource ctx_res;
    struct {
        struct virtio_gpu_cmd_submit submit;
        uint32_t cmd;
    } submit;
    struct virtio_gpu_transfer_host_3d t3d;
    struct virtio_gpu_set_scanout ss;
    struct virtio_gpu_resource_unref unref;
    struct virtio_gpu_update_cursor cur;
    struct virtio_gpu_ctrl_hdr *caps;
    QDict *rsp, *error;
    g_autofree char *uri = NULL;
    uint64_t backing;
    uint32_t capset_size, len;

    if (!qtest_has_device("virtio-gpu-gl-pci")) {
        g_test_skip("virtio-gpu-gl-pci is not available");
        return;
    }

    gpu_test_start(&t, "virtio-gpu-gl-pci", "-display egl-headless");

    g_assert_cmpuint(qvirtio_config_readl(&t.dev->vdev,
                                          offsetof(struct virtio_gpu_config,
                                                   num_capsets)), >, 0);

    memset(&gci, 0, sizeof(gci));
    gpu_req_init(&gci.hdr, VIRTIO_GPU_CMD_GET_CAPSET_INFO);
    len = gpu_cmd(&t, &gci, sizeof(gci), &rci, sizeof(rci));
    g_assert_cmphex(le32_to_cpu(rci.hdr.type), ==,
                    VIRTIO_GPU_RESP_OK_CAPSET_INFO);
    g_assert_cmpuint(len, ==, sizeof(rci));
    g_assert_cmpuint(le32_to_cpu(rci.capset_id), ==, VIRTIO_GPU_CAPSET_VIRGL);
    g_assert_cmpuint(le32_to_cpu(rci.capset_max_version), >, 0);
    g_assert_cmpuint(le32_to_cpu(rci.capset_max_size), >, 0);

    /* The capset blob is the response header followed by the data. */
    capset_size = le32_to_cpu(rci.capset_max_size);
    caps = g_malloc0(sizeof(*caps) + capset_size);
    memset(&gc, 0, sizeof(gc));
    gpu_req_init(&gc.hdr, VIRTIO_GPU_CMD_GET_CAPSET);
    gc.capset_id = cpu_to_le32(VIRTIO_GPU_CAPSET_VIRGL);
    len = gpu_cmd(&t, &gc, sizeof(gc), caps, sizeof(*caps) + capset_size);
    g_assert_cmphex(le32_to_cpu(caps->type), ==, VIRTIO_GPU_RESP_OK_CAPSET);
    g_assert_cmpuint(len, ==, sizeof(*caps) + capset_size);
    g_free(caps);

    memset(&cc, 0, sizeof(cc));
    gpu_req_init(&cc.hdr, VIRTIO_GPU_CMD_CTX_CREATE);
    cc.hdr.ctx_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &cc, sizeof(cc), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&c3d, 0, sizeof(c3d));
    gpu_req_init(&c3d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
    c3d.resource_id = cpu_to_le32(1);
    c3d.target = cpu_to_le32(2);       /* PIPE_TEXTURE_2D */
    c3d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    c3d.bind = cpu_to_le32(1 << 1);    /* VIRGL_BIND_RENDER_TARGET */
    c3d.width = cpu_to_le32(GPU_RES_WIDTH);
    c3d.height = cpu_to_le32(GPU_RES_HEIGHT);
    c3d.depth = cpu_to_le32(1);
    c3d.array_size = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &c3d, sizeof(c3d), VIRTIO_GPU_RESP_OK_NODATA);

    backing = guest_alloc(&t.qs->alloc, GPU_RES_SIZE);
    memset(&att, 0, sizeof(att));
    gpu_req_init(&att.att.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    att.att.resource_id = cpu_to_le32(1);
    att.att.nr_entries = cpu_to_le32(1);
    att.entry.addr = cpu_to_le64(backing);
    att.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(&t, &att, sizeof(att), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&ctx_res, 0, sizeof(ctx_res));
    gpu_req_init(&ctx_res.hdr, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE);
    ctx_res.hdr.ctx_id = cpu_to_le32(1);
    ctx_res.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &ctx_res, sizeof(ctx_res), VIRTIO_GPU_RESP_OK_NODATA);

    /* Submit a single NOP to the context. */
    memset(&submit, 0, sizeof(submit));
    gpu_req_init(&submit.submit.hdr, VIRTIO_GPU_CMD_SUBMIT_3D);
    submit.submit.hdr.ctx_id = cpu_to_le32(1);
    submit.submit.size = cpu_to_le32(sizeof(submit.cmd));
    gpu_cmd_nodata(&t, &submit, sizeof(submit), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&t3d, 0, sizeof(t3d));
    gpu_req_init(&t3d.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D);
    t3d.hdr.ctx_id = cpu_to_le32(1);
    t3d.box.w = cpu_to_le32(GPU_RES_WIDTH);
    t3d.box.h = cpu_to_le32(GPU_RES_HEIGHT);
    t3d.box.d = cpu_to_le32(1);
    t3d.stride = cpu_to_le32(GPU_RES_WIDTH * 4);
    t3d.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &t3d, sizeof(t3d), VIRTIO_GPU_RESP_OK_NODATA);

    t3d.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D);
    gpu_cmd_nodata(&t, &t3d, sizeof(t3d), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&ss, 0, sizeof(ss));
    gpu_req_init(&ss.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    ss.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ss.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ss.scanout_id = cpu_to_le32(0);
    ss.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &ss, sizeof(ss), VIRTIO_GPU_RESP_OK_NODATA);

    ss.resource_id = cpu_to_le32(0);
    gpu_cmd_nodata(&t, &ss, sizeof(ss), VIRTIO_GPU_RESP_OK_NODATA);

    /* The cursor queue also works with a 3D resource. */
    memset(&cur, 0, sizeof(cur));
    gpu_req_init(&cur.hdr, VIRTIO_GPU_CMD_UPDATE_CURSOR);
    cur.pos.scanout_id = cpu_to_le32(0);
    cur.resource_id = cpu_to_le32(1);
    gpu_cursor_cmd(&t, &cur, sizeof(cur));

    memset(&cur, 0, sizeof(cur));
    gpu_req_init(&cur.hdr, VIRTIO_GPU_CMD_MOVE_CURSOR);
    cur.pos.scanout_id = cpu_to_le32(0);
    cur.pos.x = cpu_to_le32(8);
    cur.pos.y = cpu_to_le32(8);
    gpu_cursor_cmd(&t, &cur, sizeof(cur));

    gpu_req_init(&ctx_res.hdr, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE);
    ctx_res.hdr.ctx_id = cpu_to_le32(1);
    ctx_res.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &ctx_res, sizeof(ctx_res), VIRTIO_GPU_RESP_OK_NODATA);

    gpu_req_init(&req, VIRTIO_GPU_CMD_CTX_DESTROY);
    req.ctx_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &req, sizeof(req), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&unref, 0, sizeof(unref));
    gpu_req_init(&unref.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    unref.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&t, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    /* Virgl resources cannot be migrated. */
    uri = g_strdup_printf("unix:%s/qtest-virtio-gpu-gl-mig-%d.sock",
                          g_get_tmp_dir(), getpid());
    rsp = qtest_qmp(t.qs->qts,
                    "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }",
                    uri);
    g_assert(qdict_haskey(rsp, "error"));
    error = qdict_get_qdict(rsp, "error");
    g_assert(strstr(qdict_get_str(error, "desc"),
                    "virgl is not yet migratable"));
    qobject_unref(rsp);

    guest_free(&t.qs->alloc, backing);
    gpu_test_stop(&t);
}

static bool qom_has_property(QTestState *qts, const char *path,
                             const char *property)
{
    QDict *rsp;
    QList *list;
    QListEntry *entry;
    bool found = false;

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-list', 'arguments': "
                    "{ 'path': %s } }", path);
    list = qdict_get_qlist(rsp, "return");
    QLIST_FOREACH_ENTRY(list, entry) {
        QDict *prop = qobject_to(QDict, qlist_entry_obj(entry));

        if (prop && !g_strcmp0(qdict_get_str(prop, "name"), property)) {
            found = true;
            break;
        }
    }
    qobject_unref(rsp);
    return found;
}

static void test_migration(void)
{
    GPUTest src;
    QOSState *dst;
    QDict *rsp;
    g_autofree char *uri = NULL;
    g_autofree char *incoming = NULL;
    struct virtio_gpu_resource_create_2d c2d;
    struct {
        struct virtio_gpu_resource_attach_backing att;
        struct virtio_gpu_mem_entry entry;
    } att;
    struct virtio_gpu_transfer_to_host_2d t2d;
    struct virtio_gpu_set_scanout ss;
    uint64_t backing;
    void *data;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    uri = g_strdup_printf("unix:%s/qtest-virtio-gpu-mig-%d.sock",
                          g_get_tmp_dir(), getpid());
    incoming = g_strdup_printf("-incoming %s", uri);

    gpu_test_start(&src, "virtio-gpu-pci", "");

    backing = guest_alloc(&src.qs->alloc, GPU_RES_SIZE);
    data = g_malloc(GPU_RES_SIZE);
    memset(data, 0x5a, GPU_RES_SIZE);
    qtest_memwrite(src.qs->qts, backing, data, GPU_RES_SIZE);
    g_free(data);

    memset(&c2d, 0, sizeof(c2d));
    gpu_req_init(&c2d.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c2d.resource_id = cpu_to_le32(1);
    c2d.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    c2d.width = cpu_to_le32(GPU_RES_WIDTH);
    c2d.height = cpu_to_le32(GPU_RES_HEIGHT);
    gpu_cmd_nodata(&src, &c2d, sizeof(c2d), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&att, 0, sizeof(att));
    gpu_req_init(&att.att.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    att.att.resource_id = cpu_to_le32(1);
    att.att.nr_entries = cpu_to_le32(1);
    att.entry.addr = cpu_to_le64(backing);
    att.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(&src, &att, sizeof(att), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&t2d, 0, sizeof(t2d));
    gpu_req_init(&t2d.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    t2d.r.width = cpu_to_le32(GPU_RES_WIDTH);
    t2d.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    t2d.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&src, &t2d, sizeof(t2d), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&ss, 0, sizeof(ss));
    gpu_req_init(&ss.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    ss.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ss.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ss.scanout_id = cpu_to_le32(0);
    ss.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&src, &ss, sizeof(ss), VIRTIO_GPU_RESP_OK_NODATA);

    dst = qtest_pc_boot("-vga none -device virtio-gpu-pci,id=gpu0,"
                        "addr=04.0 %s", incoming);

    migrate(src.qs, dst, uri);

    /*
     * The destination now has the scanout that was set up on the source,
     * which is only possible if the device state was migrated.  The C
     * device does not publish the state as a property, so only check it
     * when it is available.
     */
    if (qom_has_property(dst->qts, "/machine/peripheral/gpu0",
                         "scanout-enabled")) {
        rsp = qtest_qmp(dst->qts,
                        "{ 'execute': 'qom-get', 'arguments': { 'path': "
                        "'/machine/peripheral/gpu0', 'property': "
                        "'scanout-enabled' } }");
        g_assert_true(qdict_get_bool(rsp, "return"));
        qobject_unref(rsp);
    }

    qtest_shutdown(dst);
    gpu_test_stop(&src);
}

static void test_blob_migration(void)
{
    GPUTest src;
    QOSState *dst;
    QDict *rsp;
    g_autofree char *uri = NULL;
    g_autofree char *incoming = NULL;
    struct {
        struct virtio_gpu_resource_create_blob cb;
        struct virtio_gpu_mem_entry entry;
    } blob;
    struct virtio_gpu_set_scanout_blob ssb;
    uint64_t backing;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    uri = g_strdup_printf("unix:%s/qtest-virtio-gpu-blob-mig-%d.sock",
                          g_get_tmp_dir(), getpid());
    incoming = g_strdup_printf("-incoming %s " GPU_BLOB_ARGS, uri);

    gpu_test_start(&src, "virtio-gpu-pci,blob=on", GPU_BLOB_ARGS);

    backing = guest_alloc(&src.qs->alloc, GPU_RES_SIZE);

    memset(&blob, 0, sizeof(blob));
    gpu_req_init(&blob.cb.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
    blob.cb.resource_id = cpu_to_le32(1);
    blob.cb.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
    blob.cb.nr_entries = cpu_to_le32(1);
    blob.cb.size = cpu_to_le64(GPU_RES_SIZE);
    blob.entry.addr = cpu_to_le64(backing);
    blob.entry.length = cpu_to_le32(GPU_RES_SIZE);
    gpu_cmd_nodata(&src, &blob, sizeof(blob), VIRTIO_GPU_RESP_OK_NODATA);

    memset(&ssb, 0, sizeof(ssb));
    gpu_req_init(&ssb.hdr, VIRTIO_GPU_CMD_SET_SCANOUT_BLOB);
    ssb.scanout_id = cpu_to_le32(0);
    ssb.resource_id = cpu_to_le32(1);
    ssb.r.width = cpu_to_le32(GPU_RES_WIDTH);
    ssb.r.height = cpu_to_le32(GPU_RES_HEIGHT);
    ssb.width = cpu_to_le32(GPU_RES_WIDTH);
    ssb.height = cpu_to_le32(GPU_RES_HEIGHT);
    ssb.format = cpu_to_le32(VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    ssb.strides[0] = cpu_to_le32(GPU_RES_WIDTH * 4);
    gpu_cmd_nodata(&src, &ssb, sizeof(ssb), VIRTIO_GPU_RESP_OK_NODATA);

    dst = qtest_pc_boot("-vga none -device virtio-gpu-pci,blob=on,id=gpu0,"
                        "addr=04.0 %s", incoming);

    migrate(src.qs, dst, uri);

    /*
     * The migration only succeeds if the destination restored the blob
     * resource and the scanout that refers to it.
     */
    if (qom_has_property(dst->qts, "/machine/peripheral/gpu0",
                         "scanout-enabled")) {
        rsp = qtest_qmp(dst->qts,
                        "{ 'execute': 'qom-get', 'arguments': { 'path': "
                        "'/machine/peripheral/gpu0', 'property': "
                        "'scanout-enabled' } }");
        g_assert_true(qdict_get_bool(rsp, "return"));
        qobject_unref(rsp);
    }

    qtest_shutdown(dst);
    gpu_test_stop(&src);
}

static void test_large_blob(void)
{
    GPUTest src;
    QOSState *dst;
    QDict *rsp, *error;
    g_autofree char *uri = NULL;
    g_autofree char *incoming = NULL;
    struct virtio_gpu_resource_create_blob cblob;
    struct virtio_gpu_resource_unref unref;

    if (!qtest_has_device("virtio-gpu-pci")) {
        g_test_skip("virtio-gpu-pci is not available");
        return;
    }

    uri = g_strdup_printf("unix:%s/qtest-virtio-gpu-large-mig-%d.sock",
                          g_get_tmp_dir(), getpid());

    gpu_test_start(&src, "virtio-gpu-pci,blob=on", GPU_BLOB_ARGS);

    memset(&cblob, 0, sizeof(cblob));
    gpu_req_init(&cblob.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
    cblob.resource_id = cpu_to_le32(1);
    cblob.blob_mem = cpu_to_le32(VIRTIO_GPU_BLOB_MEM_GUEST);
    cblob.size = cpu_to_le64(5ULL * 1024 * 1024 * 1024);
    gpu_cmd_nodata(&src, &cblob, sizeof(cblob), VIRTIO_GPU_RESP_OK_NODATA);

    /* A blob that does not fit the migration stream blocks migration. */
    rsp = qtest_qmp(src.qs->qts,
                    "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }",
                    uri);
    g_assert(qdict_haskey(rsp, "error"));
    error = qdict_get_qdict(rsp, "error");
    g_assert_nonnull(strstr(qdict_get_str(error, "desc"),
                            "a large virtio-gpu blob is present"));
    qobject_unref(rsp);

    memset(&unref, 0, sizeof(unref));
    gpu_req_init(&unref.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    unref.resource_id = cpu_to_le32(1);
    gpu_cmd_nodata(&src, &unref, sizeof(unref), VIRTIO_GPU_RESP_OK_NODATA);

    /* Removing the blob lifts the blocker again. */
    incoming = g_strdup_printf("-incoming %s " GPU_BLOB_ARGS, uri);
    dst = qtest_pc_boot("-vga none -device virtio-gpu-pci,blob=on,id=gpu0,"
                        "addr=04.0 %s", incoming);
    migrate(src.qs, dst, uri);
    qtest_shutdown(dst);

    gpu_test_stop(&src);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/virtio-gpu/pci/2d", test_2d_pci);
    qtest_add_func("/virtio-gpu/max-hostmem", test_max_hostmem);
    qtest_add_func("/virtio-gpu/hostmem", test_hostmem);
    qtest_add_func("/virtio-gpu/vga/2d", test_2d_vga);
    qtest_add_func("/virtio-gpu/pci/blob", test_blob_pci);
    qtest_add_func("/virtio-gpu/pci/gl", test_gl);
    qtest_add_func("/virtio-gpu/migration", test_migration);
    qtest_add_func("/virtio-gpu/blob-migration", test_blob_migration);
    qtest_add_func("/virtio-gpu/large-blob", test_large_blob);

    return g_test_run();
}
