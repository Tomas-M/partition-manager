#define _GNU_SOURCE
#include "partition-manager.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <unistd.h>

/* Unit tests use an ordinary four-extent disk with no host device access. */
static Disk *sample(void)
{
    Disk *disk=disk_new("/dev/example");
    disk->bytes=512*10000; disk->first=100; disk->last=9999;
    g_free(disk->label); disk->label=g_strdup("gpt");
    for (guint i=1; i<=3; i++)
    {
        Partition *part=partition_new(); part->number=i; part->origin=i; part->start=100+(i-1)*1000; part->size=1000;
        g_ptr_array_add(disk->parts,part);
    }
    g_ptr_array_unref(disk->base); disk->base=parts_copy(disk->parts);
    return disk;
}

/* Removing adjacent extents exposes one derived free interval, including padding. */
static void test_merge(void)
{
    Disk *disk=sample(); g_ptr_array_remove_index(disk->parts,1);
    GArray *free=free_regions(disk); g_assert_cmpuint(free->len,==,2); g_array_unref(free);
    g_ptr_array_remove_index(disk->parts,1);
    free=free_regions(disk); g_assert_cmpuint(free->len,==,1);
    Region region=g_array_index(free,Region,0); g_assert_cmpuint(region.start,==,1100); g_assert_cmpuint(region.size,==,8900);
    g_array_unref(free); disk_free(disk);
}

/* Rejected moves, shrinking and overlaps never reach the command layer. */
static void test_validation(void)
{
    Disk *disk=sample(); GError *error=NULL;
    g_assert_true(validate_plan(disk,&error));
    Partition *part=disk->parts->pdata[1]; part->start++;
    g_assert_false(validate_plan(disk,&error)); g_clear_error(&error); part->start--;
    part->size--;
    g_assert_false(validate_plan(disk,&error)); g_clear_error(&error); part->size++;
    part->start=101;
    g_assert_false(validate_plan(disk,&error)); g_clear_error(&error);
    disk_free(disk);
}

/* Undo copies must retain the original baseline independently of draft geometry. */
static void test_snapshot(void)
{
    Disk *disk=sample(), *copy=disk_copy(disk);
    ((Partition *)copy->parts->pdata[0])->size=500;
    g_assert_cmpuint(((Partition *)disk->parts->pdata[0])->size,==,1000);
    g_assert_false(disk_changed(disk)); g_assert_true(disk_changed(copy));
    disk_free(copy); disk_free(disk);
}

/* Whole-device filesystems are inventory entries, not newly requested partitions. */
static void test_whole_filesystem(void)
{
    Disk *disk=disk_new("/dev/example"); Partition *whole=partition_new();
    whole->size=10000; g_free(whole->fs); whole->fs=g_strdup("squashfs");
    g_ptr_array_add(disk->parts,whole);
    g_ptr_array_unref(disk->base); disk->base=parts_copy(disk->parts);
    g_assert_false(layout_changed(disk)); g_assert_false(disk_changed(disk));
    disk->new_table=TRUE; g_assert_true(disk_changed(disk));
    disk_free(disk);
}

/* Recreating the same partition number is a create/delete pair, not a forbidden move. */
static void test_recreate(void)
{
    Disk *disk=sample(); Partition *part=disk->parts->pdata[1];
    part->origin=0; part->start+=10; part->size-=20;
    GError *error=NULL; g_assert_true(validate_plan(disk,&error));
    char *plan=plan_description(disk);
    g_assert_nonnull(strstr(plan,"Delete partition 2")); g_assert_nonnull(strstr(plan,"Create partition 2"));
    g_free(plan); disk_free(disk);
}

/* Script names cannot inject headers; non-ASCII names and GPT attributes survive. */
static void test_script(void)
{
    Disk *disk=sample(); Partition *part=disk->parts->pdata[0];
    g_free(part->name); part->name=g_strdup("数据 \"D\"\nlabel: dos");
    g_free(part->attrs); part->attrs=g_strdup("RequiredPartition GUID:60");
    char *script=disk_script(disk);
    g_assert_nonnull(strstr(script,"数据 \\\"D\\\" label: dos"));
    g_assert_nonnull(strstr(script,"attrs=\"RequiredPartition GUID:60\""));
    g_assert_null(strstr(script,"\nlabel: dos"));
    g_free(script); disk_free(disk);
}

/* Device artwork follows semantic type and transport, with RAID taking priority. */
static void test_icons(void)
{
    Disk *disk=sample(); g_assert_cmpstr(device_icon(disk),==,"hard-drive");
    g_free(disk->transport); disk->transport=g_strdup("usb"); g_assert_cmpstr(device_icon(disk),==,"usb");
    g_free(disk->kind); disk->kind=g_strdup("raid1"); g_assert_cmpstr(device_icon(disk),==,"server");
    g_free(disk->kind); disk->kind=g_strdup("lvm"); g_assert_cmpstr(device_icon(disk),==,"layer-group");
    disk_free(disk);
}

/* Tests fail immediately with the real tool's diagnostic rather than continuing writes. */
static void run(const char *const *argv)
{
    GError *error=NULL;
    if (!command_run(argv,NULL,-1,NULL,NULL,&error)) g_error("%s",error->message);
}

typedef struct { guint completed, total, calls; gboolean finished; } Progress;

/* A failed or partial operation must never report complete or move progress backwards. */
static void record_progress(const char *step, guint completed, guint total, gpointer data)
{
    Progress *progress=data;
    if (!completed) *progress=(Progress){.total=total};
    g_assert_nonnull(step); g_assert_cmpuint(total,>,0); g_assert_cmpuint(total,==,progress->total);
    g_assert_cmpuint(completed,>=,progress->completed); g_assert_cmpuint(completed,<=,total);
    progress->completed=completed; progress->finished=completed==total; progress->calls++;
}

/* A fully owned sparse file exercises actual sfdisk script parsing and readback. */
static void test_file_tables(void)
{
    Progress progress={0}; ApplyOptions options={.progress=record_progress,.progress_data=&progress};
    GError *error=NULL; g_assert_true(engine_init(&error));
    char *directory=g_dir_make_tmp("partitions-test-XXXXXX",&error), *path=g_build_filename(directory,"disk.img",NULL), *backup=g_build_filename(directory,"backups",NULL);
    int fd=open(path,O_CREAT|O_RDWR,0600); g_assert_cmpint(fd,>=,0); g_assert_cmpint(ftruncate(fd,128*1048576),==,0); close(fd);
    for (guint mode=0; mode<2; mode++)
    {
        Disk *disk=engine_read(path,&error); if (!disk) g_error("%s",error->message);
        g_assert_true(engine_new_table(disk,mode?"dos":"gpt",&error));
        Partition *part=partition_new(); part->number=1; part->start=disk->first; part->size=32768;
        g_free(part->type); part->type=g_strdup(filesystem_type(disk,"ext4"));
        if (!mode) { g_free(part->name); part->name=g_strdup("Data 数据"); g_free(part->attrs); part->attrs=g_strdup("RequiredPartition GUID:60"); }
        else part->bootable=TRUE;
        unsigned char boot[440]; memset(boot,0x5a,sizeof boot);
        fd=open(path,O_RDWR); g_assert_cmpint(pwrite(fd,boot,sizeof boot,0),==,sizeof boot); close(fd);
        g_ptr_array_add(disk->parts,part); GString *log=g_string_new(NULL);
        if (!engine_apply(disk,backup,log,&options,&error)) g_error("%s\n%s",error->message,log->str);
        g_assert_true(progress.finished); g_assert_cmpuint(progress.calls,>=,5);
        disk_free(disk); disk=engine_read(path,&error); g_assert_nonnull(disk);
        g_assert_cmpuint(disk->parts->len,==,1); g_assert_cmpuint(((Partition *)disk->parts->pdata[0])->number,==,1);
        g_assert_cmpuint(((Partition *)disk->parts->pdata[0])->size,==,32768);
        unsigned char saved[440]; fd=open(path,O_RDONLY); g_assert_cmpint(read(fd,saved,sizeof saved),==,sizeof saved); close(fd); g_assert_cmpmem(boot,sizeof boot,saved,sizeof saved);
        g_assert_false(disk_changed(disk));
        if (!mode)
        {
            fd=open(path,O_RDWR); g_assert_cmpint(ftruncate(fd,256*1048576),==,0); close(fd); disk_free(disk);
            disk=engine_read(path,&error); g_assert_nonnull(disk); g_assert_cmpuint(disk->last,<,capacity_last(disk));
            disk->repair=TRUE; disk->last=capacity_last(disk);
            if (!engine_apply(disk,backup,log,&options,&error)) g_error("GPT repair: %s\n%s",error->message,log->str);
            disk_free(disk); disk=engine_read(path,&error); g_assert_cmpuint(disk->last,==,capacity_last(disk));
        }
        disk_free(disk); g_string_free(log,TRUE);
    }
    g_test_message("File-image test workspace: %s",directory);
    const char *remove[]={"rm","-rf","--",directory,NULL}; run(remove);
    g_free(directory); g_free(path); g_free(backup);
}

/* Replacing a whole-device filesystem must remove its signature for GPT and MBR. */
static void test_new_table_signatures(void)
{
    GError *error=NULL; g_assert_true(engine_init(&error)); ApplyOptions options={0};
    char *directory=g_dir_make_tmp("partitions-test-XXXXXX",&error), *path=g_build_filename(directory,"disk.img",NULL), *backup=g_build_filename(directory,"backups",NULL);
    for (guint mode=0;mode<2;mode++)
    {
        int fd=open(path,O_CREAT|O_TRUNC|O_RDWR,0600); g_assert_cmpint(fd,>=,0); g_assert_cmpint(ftruncate(fd,128*1048576),==,0); close(fd);
        const char *format[]={"mkfs.ext4","-F",path,NULL}; run(format);
        Disk *disk=engine_read(path,&error); g_assert_nonnull(disk);
        g_assert_true(engine_new_table(disk,mode?"dos":"gpt",&error)); GString *log=g_string_new(NULL);
        if (!engine_apply(disk,backup,log,&options,&error)) g_error("%s\n%s",error->message,log->str);
        const char *probe[]={"blkid","-p","-o","export",path,NULL}; char *output=NULL;
        g_assert_true(command_run(probe,NULL,-1,&output,NULL,&error));
        g_assert_nonnull(strstr(output,mode?"PTTYPE=dos":"PTTYPE=gpt")); g_assert_null(strstr(output,"TYPE=ext4"));
        g_free(output); disk_free(disk); g_string_free(log,TRUE);
    }
    const char *remove[]={"rm","-rf","--",directory,NULL}; run(remove);
    g_free(directory); g_free(path); g_free(backup);
}

/* Construct a new desired partition using only the current sfdisk catalogue. */
static void add_partition(Disk *disk, guint number, guint start_mib, guint size_mib, const char *fs)
{
    Partition *part=partition_new(); part->number=number; part->start=(guint64)start_mib*1048576/disk->sector; part->size=(guint64)size_mib*1048576/disk->sector;
    g_free(part->type); part->type=g_strdup(filesystem_type(disk,fs)); g_assert_nonnull(part->type);
    g_free(part->format); part->format=g_strdup(fs); g_ptr_array_add(disk->parts,part);
}

/* Integration writes are allowed only to a loop backed by this test's /tmp file. */
static int integration(const char *path)
{
    Progress progress={0}; ApplyOptions options={.progress=record_progress,.progress_data=&progress};
    g_assert_true(g_str_has_prefix(path,"/dev/loop"));
    char *sys=g_strdup_printf("/sys/class/block/%s/loop/backing_file",strrchr(path,'/')+1), *backing=NULL;
    g_assert_true(g_file_get_contents(sys,&backing,NULL,NULL));
    g_assert_true(g_str_has_prefix(backing,"/tmp/partitions-test-"));
    g_free(sys); g_free(backing);
    GError *error=NULL; g_assert_true(engine_init(&error));
    Disk *disk=engine_read(path,&error); if (!disk) g_error("%s",error->message);
    GPtrArray *hidden=engine_scan(path,FALSE,&error), *visible=engine_scan(path,TRUE,&error);
    g_assert_nonnull(hidden); g_assert_cmpuint(hidden->len,==,0);
    g_assert_nonnull(visible); g_assert_cmpuint(visible->len,==,1);
    g_assert_cmpstr(((Disk *)visible->pdata[0])->path,==,path);
    g_ptr_array_unref(hidden); g_ptr_array_unref(visible);
    g_assert_true(engine_new_table(disk,"gpt",&error));
    add_partition(disk,1,1,128,"ext4"); add_partition(disk,2,257,512,"vfat");
    add_partition(disk,3,800,320,"xfs"); add_partition(disk,4,1200,256,"btrfs");
    add_partition(disk,5,1664,64,"ntfs"); add_partition(disk,6,1800,128,"exfat");
    for (guint i=0;i<disk->parts->len;i++)
    {
        Partition *part=disk->parts->pdata[i];
        g_free(part->name); part->name=g_strdup("GPT name");
        g_free(part->fslabel); part->fslabel=g_strdup("INITIAL");
    }
    GString *log=g_string_new(NULL); char *backup=g_dir_make_tmp("partitions-test-backups-XXXXXX",&error);
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Initial format: %s\n%s",error->message,log->str);
    g_assert_true(progress.finished); g_assert_cmpuint(progress.calls,>=,11);
    disk_free(disk); disk=engine_read(path,&error);
    g_assert_cmpstr(((Partition *)disk->parts->pdata[0])->fs,==,"ext4");
    g_assert_cmpstr(((Partition *)disk->parts->pdata[1])->fs,==,"vfat");
    g_assert_cmpstr(find_part(disk->parts,3)->fs,==,"xfs");
    g_assert_cmpstr(find_part(disk->parts,4)->fs,==,"btrfs");
    g_assert_cmpstr(find_part(disk->parts,5)->fs,==,"ntfs");
    g_assert_cmpstr(find_part(disk->parts,6)->fs,==,"exfat");
    const char *labels[]={"Práce 1","My Data","XFS-DATA","Data Btrfs","Données NTFS","資料"};
    Disk *before_label=disk_copy(disk);
    for (guint pass=0;pass<2;pass++)
    {
        for (guint i=0;i<disk->parts->len;i++)
        {
            Partition *part=disk->parts->pdata[i];
            g_assert_cmpstr(part->fslabel,==,pass?labels[i]:"INITIAL");
            g_free(part->fslabel); part->fslabel=g_strdup(pass?"":labels[i]);
        }
        g_assert_true(disk_changed(disk)); g_assert_false(layout_changed(disk));
        if (!engine_apply(disk,backup,log,&options,&error)) g_error("Volume labels: %s\n%s",error->message,log->str);
        disk_free(disk); disk=engine_read(path,&error); g_assert_nonnull(disk);
        g_assert_cmpstr(disk->snapshot,==,before_label->snapshot);
        for (guint i=0;i<disk->parts->len;i++)
        {
            Partition *part=disk->parts->pdata[i], *previous=before_label->parts->pdata[i];
            g_assert_cmpstr(part->fslabel,==,pass?"":labels[i]);
            g_assert_cmpstr(part->fsuuid,==,previous->fsuuid);
        }
    }
    disk_free(before_label);
    char *mount=g_dir_make_tmp("partitions-test-mount-XXXXXX",&error), *node=g_strdup_printf("%sp1",path), *marker=g_build_filename(mount,"keep-this-file.txt",NULL);
    const char *mount_argv[]={"mount",node,mount,NULL}, *umount[]={"umount",mount,NULL}; run(mount_argv);
    g_assert_true(g_file_set_contents(marker,"Data survives filesystem growth.\n",-1,&error)); run(umount);
    Partition *part=disk->parts->pdata[0]; part->size=192*1048576/disk->sector; part->grow=TRUE;
    find_part(disk->parts,3)->size=384*1048576/disk->sector; find_part(disk->parts,3)->grow=TRUE;
    find_part(disk->parts,4)->size=384*1048576/disk->sector; find_part(disk->parts,4)->grow=TRUE;
    find_part(disk->parts,5)->size=96*1048576/disk->sector; find_part(disk->parts,5)->grow=TRUE;
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Grow ext4: %s\n%s",error->message,log->str);
    disk_free(disk); disk=engine_read(path,&error); part=disk->parts->pdata[0];
    g_assert_cmpuint(part->fsbytes,==,192*1048576);
    g_assert_cmpuint(find_part(disk->parts,3)->fsbytes,==,384*1048576);
    g_assert_cmpuint(find_part(disk->parts,4)->fsbytes,==,384*1048576);
    g_assert_cmpuint(find_part(disk->parts,5)->fsbytes,>=,95*1048576);
    /* ntfsresize schedules a Windows check; reject the next growth before changing geometry. */
    find_part(disk->parts,5)->size=112*1048576/disk->sector; find_part(disk->parts,5)->grow=TRUE;
    g_assert_false(engine_apply(disk,backup,log,&options,&error)); g_assert_nonnull(strstr(error->message,"scheduled for check")); g_clear_error(&error);
    disk_free(disk); disk=engine_read(path,&error); part=disk->parts->pdata[0];
    g_assert_cmpuint(find_part(disk->parts,5)->size,==,96*1048576/disk->sector);

    run(mount_argv); char *contents=NULL; g_assert_true(g_file_get_contents(marker,&contents,NULL,&error));
    g_assert_cmpstr(contents,==,"Data survives filesystem growth.\n"); g_free(contents);
    part->size=224*1048576/disk->sector;
    g_assert_false(engine_apply(disk,backup,log,&options,&error)); g_assert_nonnull(strstr(error->message,"in use")); g_clear_error(&error);
    /* Neither busy nor successful unmounts may signal a writable-device close to udev. */
    int events=inotify_init1(IN_NONBLOCK|IN_CLOEXEC); g_assert_cmpint(events,>=,0);
    g_assert_cmpint(inotify_add_watch(events,node,IN_CLOSE_WRITE),>=,0);
    /* A process using the mount must prevent unmount; retrying preserves the plan. */
    int held=open(marker,O_RDONLY); g_assert_cmpint(held,>=,0);
    g_assert_false(engine_unmount(disk,&error)); g_assert_nonnull(strstr(error->message,node)); g_clear_error(&error);
    Disk *usage=engine_recheck(disk,&error); g_assert_nonnull(usage); g_assert_true(usage->busy); disk_free(usage); close(held);
    char *bind=g_dir_make_tmp("partitions-test-mount-é space-XXXXXX",&error);
    const char *bind_argv[]={"mount","--bind",mount,bind,NULL}; run(bind_argv);
    g_assert_true(engine_unmount(disk,&error)); g_assert_no_error(error);
    char event[sizeof(struct inotify_event)];
    g_assert_cmpint(read(events,event,sizeof(event)),==,-1); g_assert_cmpint(errno,==,EAGAIN); close(events);
    const char *still_mounted[]={"findmnt","--mountpoint",bind,NULL};
    g_assert_false(command_run(still_mounted,NULL,-1,NULL,NULL,&error)); g_clear_error(&error);
    g_assert_cmpint(rmdir(bind),==,0); g_free(bind);
    usage=engine_recheck(disk,&error); g_assert_nonnull(usage); g_assert_false(usage->busy);
    g_assert_cmpstr(disk->snapshot,==,usage->snapshot); g_assert_cmpuint(part->size,==,224*1048576/disk->sector); disk_free(usage);
    int lock=open(path,O_RDWR); g_assert_cmpint(flock(lock,LOCK_EX),==,0);
    g_assert_false(engine_apply(disk,backup,log,&options,&error)); g_assert_nonnull(strstr(error->message,"Another program")); g_assert_false(progress.finished); g_clear_error(&error); close(lock);
    const char *rename[]={"sfdisk","--part-label",path,"1","Externally changed",NULL}; run(rename);
    g_assert_false(engine_apply(disk,backup,log,&options,&error)); g_assert_nonnull(strstr(error->message,"changed")); g_clear_error(&error);
    disk_free(disk); disk=engine_read(path,&error);
    g_assert_cmpuint(((Partition *)disk->parts->pdata[0])->size,==,192*1048576/disk->sector);
    run(mount_argv); options.allow_busy=TRUE;
    part=find_part(disk->parts,1); part->size=224*1048576/disk->sector; part->grow=TRUE;
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Mounted ext4 growth: %s\n%s",error->message,log->str);
    disk_free(disk); disk=engine_read(path,&error); g_assert_cmpuint(find_part(disk->parts,1)->fsbytes,==,224*1048576);
    for (guint number=3;number<=4;number++)
    {
        char *fsnode=g_strdup_printf("%sp%u",path,number), *fsmount=g_dir_make_tmp("partitions-test-mount-XXXXXX",&error);
        const char *attach[]={"mount",fsnode,fsmount,NULL}, *detach[]={"umount",fsmount,NULL}; run(attach);
        disk_free(disk); disk=engine_read(path,&error); Partition *grown=find_part(disk->parts,number);
        grown->size=(guint64)(number==3?392:416)*1048576/disk->sector; grown->grow=TRUE;
        g_free(grown->fslabel); grown->fslabel=g_strdup("Online");
        if (!engine_apply(disk,backup,log,&options,&error)) g_error("Mounted filesystem growth: %s\n%s",error->message,log->str);
        run(detach); rmdir(fsmount); g_free(fsnode); g_free(fsmount);
        disk_free(disk); disk=engine_read(path,&error);
        g_assert_cmpuint(find_part(disk->parts,number)->fsbytes,==,(guint64)(number==3?392:416)*1048576);
        g_assert_cmpstr(find_part(disk->parts,number)->fslabel,==,"Online");
    }

    /* A label-only change to a mounted ext4 volume needs no acknowledgement. */
    options.allow_busy=FALSE;
    part=find_part(disk->parts,1);
    g_free(part->fslabel); part->fslabel=g_strdup("Práce live");
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Mounted ext4 label: %s\n%s",error->message,log->str);
    disk_free(disk); disk=engine_read(path,&error);
    g_assert_cmpstr(find_part(disk->parts,1)->fslabel,==,"Práce live");
    g_assert_true(find_part(disk->parts,1)->busy);

    /* An offline label operation can unmount only its own target. */
    char *fat_node=g_strdup_printf("%sp2",path), *fat_mount=g_dir_make_tmp("partitions-test-mount-XXXXXX",&error);
    const char *mount_fat[]={"mount",fat_node,fat_mount,NULL}; run(mount_fat);
    part=find_part(disk->parts,2);
    g_free(part->fslabel); part->fslabel=g_strdup("FAT NEW");
    g_assert_false(engine_apply(disk,backup,log,&options,&error)); g_assert_nonnull(strstr(error->message,"Unmount")); g_clear_error(&error);
    g_assert_true(engine_unmount(disk,&error)); g_assert_no_error(error);
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Offline FAT label: %s\n%s",error->message,log->str);
    rmdir(fat_mount); g_free(fat_mount); g_free(fat_node);
    disk_free(disk); disk=engine_read(path,&error);
    g_assert_cmpstr(find_part(disk->parts,2)->fslabel,==,"FAT NEW");

    /* Reuse the deleted number with new boundaries beside the live ext4 partition. */
    g_assert_true(g_ptr_array_remove(disk->parts,find_part(disk->parts,2)));
    add_partition(disk,2,260,512,"vfat");
    add_partition(disk,7,225,16,"ext4");
    g_assert_true(engine_unmount(disk,&error)); g_assert_no_error(error);
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Recreate beside mounted source: %s\n%s",error->message,log->str);
    g_assert_false(options.reboot_required);
    g_assert_true(g_file_get_contents(marker,&contents,NULL,&error)); g_assert_cmpstr(contents,==,"Data survives filesystem growth.\n"); g_free(contents);
    disk_free(disk); disk=engine_read(path,&error);
    g_assert_cmpuint(find_part(disk->parts,2)->start,==,260*1048576/disk->sector);
    g_assert_cmpstr(find_part(disk->parts,2)->fs,==,"vfat");
    g_assert_cmpstr(find_part(disk->parts,7)->fs,==,"ext4");
    for (guint i=0;i<disk->parts->len;i++) if (((Partition *)disk->parts->pdata[i])->number==1) { g_ptr_array_remove_index(disk->parts,i); break; }
    options.allow_busy=TRUE;
    if (!engine_apply(disk,backup,log,&options,&error)) g_error("Delete mounted entry: %s\n%s",error->message,log->str);
    g_assert_true(options.reboot_required);
    g_assert_true(g_file_get_contents(marker,&contents,NULL,&error)); g_free(contents); run(umount);
    g_print("PASS: native formatters, growth, online labels, targeted unmount, partition replacement beside a mounted source, restart deferral, locks and stale-plan checks.\n%s",log->str);
    disk_free(disk); g_string_free(log,TRUE); rmdir(mount);
    const char *remove[]={"rm","-rf","--",backup,NULL}; run(remove);
    g_free(backup); g_free(mount); g_free(node); g_free(marker); return 0;
}

/* A FAT filesystem starting at sector zero is not an empty MBR partition table. */
static void test_whole_fat_filesystem(void)
{
    GError *error=NULL; g_assert_true(engine_init(&error));
    char *directory=g_dir_make_tmp("partitions-test-fat-XXXXXX",&error), *path=g_build_filename(directory,"disk.img",NULL);
    int fd=open(path,O_CREAT|O_RDWR,0600); g_assert_cmpint(fd,>=,0); g_assert_cmpint(ftruncate(fd,128*1048576),==,0); close(fd);
    const char *format[]={"mkfs.fat","-F","32","-n","NEW VOLUME",path,NULL}; run(format);
    Disk *disk=engine_read(path,&error); g_assert_nonnull(disk);
    g_assert_cmpstr(disk->label,==,""); g_assert_cmpuint(disk->parts->len,==,1);
    Partition *whole=disk->parts->pdata[0]; g_assert_cmpuint(whole->number,==,0);
    g_assert_cmpstr(whole->fs,==,"vfat"); g_assert_cmpuint(whole->size,==,disk->bytes/disk->sector);
    g_assert_cmpstr(whole->fslabel,==,"NEW VOLUME"); g_assert_cmpstr(whole->name,==,"");
    disk_free(disk); fd=open(path,O_TRUNC|O_RDWR); g_assert_cmpint(fd,>=,0); g_assert_cmpint(ftruncate(fd,128*1048576),==,0); close(fd);
    const char *label="数据 \\Disk", *ext4[]={"mkfs.ext4","-F","-L",label,path,NULL}; run(ext4);
    disk=engine_read(path,&error); g_assert_nonnull(disk); whole=disk->parts->pdata[0];
    g_assert_cmpstr(whole->fslabel,==,label); g_assert_cmpstr(whole->name,==,"");
    disk_free(disk); g_assert_cmpint(unlink(path),==,0); g_assert_cmpint(rmdir(directory),==,0); g_free(path); g_free(directory);
}

/* Run model/file tests by default; loop integration requires its explicit argument. */
int main(int argc, char **argv)
{
    if (argc==3 && !strcmp(argv[1],"--integration")) return integration(argv[2]);
    g_test_init(&argc,&argv,NULL);
    g_test_add_func("/model/free-consolidation",test_merge);
    g_test_add_func("/model/geometry-validation",test_validation);
    g_test_add_func("/model/independent-snapshots",test_snapshot);
    g_test_add_func("/model/whole-device-filesystem",test_whole_filesystem);
    g_test_add_func("/model/delete-and-recreate",test_recreate);
    g_test_add_func("/model/quoted-script",test_script);
    g_test_add_func("/model/device-icons",test_icons);
    g_test_add_func("/engine/file-tables-and-gpt-repair",test_file_tables);
    g_test_add_func("/engine/new-table-removes-filesystem-signature",test_new_table_signatures);
    g_test_add_func("/engine/whole-device-fat-is-not-an-empty-mbr",test_whole_fat_filesystem);
    return g_test_run();
}
