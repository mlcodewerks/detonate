

/* Device setup and execution for the libretro core. */

#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#include "core/log.h"
#ifdef N64EMU_USF
#include "usf/internal.h"
#endif
#include "core/types.h"
#include "core/audio.h"
#include "core/clock.h"
#include "core/controller_input.h"
#include "core/input.h"
#include "core/joybus.h"
#include "core/rumble.h"
#include "core/storage.h"
#include "core/controller.h"
#include "device/device.h"
#include "device/disk.h"
#include "device/controllers.h"
#include "device/gb.h"
#include "device/pif.h"
#include "device/rcp/rsp/p_rsp/dpc_bridge.h"

#include "main.h"
#include "savestates.h"
#include "core/backend.h"
#if defined(PROFILE)
#include "profile.h"
#endif
#include "rom.h"
#include <utils/md5.h>
#ifdef __LIBRETRO__
#include "renderer_options.h"
#endif
#include "util.h"

#include <libretro_private.h>



#ifdef HAVE_LIBNX
#include <switch.h>
#include <sys/stat.h>
#endif

#ifdef __LIBRETRO__
#include <file/file_path.h>
#include <libretro_memory.h>
#include <core/frontend.h>
#endif // __LIBRETRO__


/* version number for Core config section */
#define CONFIG_PARAM_VERSION 1.01

/** globals **/


int         g_RomWordsLittleEndian = 0; // after loading, ROM words are in native N64 byte order (big endian). We will swap them on x86
int         g_EmulatorRunning = 0;      // need separate boolean to tell if emulator is running, since --nogui doesn't use a thread


int g_rom_pause;

/* Guest memory shared by devices and built-in backends. */
void* g_mem_base = NULL;

uint32_t g_start_address = UINT32_C(0xa4000040);

struct device g_dev;



int g_gs_vi_counter = 0;

/** static (local) variables **/
static int   l_CurrentFrame = 0;         // frame counter
static int   l_TakeScreenshot = 0;       // Tell OSD Rendering callback to take a screenshot just before drawing the OSD
static int   l_SpeedFactor = 100;        // percentage of nominal game speed at which emulator is running
static int   l_FrameAdvance = 0;         // variable to check if we pause on next frame
static int   l_MainSpeedLimit = 1;       // insert delay during vi_interrupt to keep speed at real-time

/* compatible paks */
enum { PAK_MAX_SIZE = 5 };
static size_t l_paks_idx[GAME_CONTROLLERS_COUNT];
static void* l_paks[GAME_CONTROLLERS_COUNT][PAK_MAX_SIZE];
static const struct pak_interface* l_ipaks[PAK_MAX_SIZE];
static size_t l_pak_type_idx[ACCESSORY_BIO_PAK + 1];

/*********************************************************************************************************
* static functions
*/

static const char *get_savepathdefault(const char *configpath)
{
    return "";
}

static char *get_mempaks_path(void)
{
    return "";
}

static char *get_eeprom_path(void)
{
    return "";
}

static char *get_sram_path(void)
{
    return "";
}

static char *get_flashram_path(void)
{
    return "";
}

static char *get_gb_ram_path(const char* gbrom, unsigned int control_id)
{
    const char *directory = NULL;
    environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &directory);
    return directory && *directory && gbrom
        ? formatstr("%s/%s.port%u.sav", directory, gbrom, control_id) : NULL;
}

const char *get_savestatepath(void)
{
    return "";
}

const char *get_savesrampath(void)
{
    return "";
}

const char *get_dd_disk_save_path(const char* diskname, int save_format)
{
    return diskname ? formatstr("%s%s", diskname, save_format == 0 ? ".disk_save" : ".ram") : NULL;
}

void main_message(core_log_level level, unsigned int corner, const char *format, ...)
{
    va_list ap;
    char buffer[2049];
    va_start(ap, format);
    vsnprintf(buffer, 2047, format, ap);
    buffer[2048]='\0';
    va_end(ap);

    /* send message to front-end */
    core_log(level, "%s", buffer);
}

extern retro_input_poll_t poll_cb;
void main_check_inputs(void)
{
    poll_cb();
    if (g_dev.aleck64.game != ALECK64_NONE)
        core_input_poll_aleck64(&g_dev.aleck64);
}

/*********************************************************************************************************
* global functions, for adjusting the core emulator behavior
*/
int main_set_core_defaults(void)
{
    return 1;
}

static int main_is_paused(void)
{
    return (g_EmulatorRunning && g_rom_pause);
}







core_result main_reset(int do_hard_reset)
{
    if (do_hard_reset) {
        hard_reset_device(&g_dev);
    }
    else {
        soft_reset_device(&g_dev);
    }

    return CORE_OK;
}

/*********************************************************************************************************
* global functions, callbacks from the r4300 core or from other plugins
*/



int main_stateload(const void *data)
{
  return core_state_load(&g_dev, data);
}

int main_statesave(void *data)
{
    return core_state_save(&g_dev, data);
}

void new_frame(void)
{

    /* advance the current frame */
    l_CurrentFrame++;

    if (l_FrameAdvance) {
        g_rom_pause = 1;
        l_FrameAdvance = 0;

    }
}

/* called on vertical interrupt.
 * Allow the core to perform various things */


static void main_switch_pak(int control_id)
{
    struct game_controller* cont = &g_dev.controllers[control_id];

    change_pak(cont, l_paks[control_id][l_paks_idx[control_id]], l_ipaks[l_paks_idx[control_id]]);

    if (cont->ipak != NULL) {
        core_log(CORE_LOG_INFO, "Controller %u pak changed to %s", control_id, cont->ipak->name);
    }
    else {
        core_log(CORE_LOG_INFO, "Removing pak from controller %u", control_id);
    }
}

void main_switch_next_pak(int control_id)
{
    if (l_ipaks[l_paks_idx[control_id]] == NULL ||
        ++l_paks_idx[control_id] >= PAK_MAX_SIZE) {
        l_paks_idx[control_id] = 0;
    }

    main_switch_pak(control_id);
}

static void main_switch_accessory(int control_id)
{
    l_paks_idx[control_id] = l_pak_type_idx[Controls[control_id].accessory];
    main_switch_pak(control_id);
}

void save_storage_file_libretro(void* storage)
{
}

static void open_mpk_file(struct file_storage* storage)
{
   
    storage->data = saved_memory.mempack;
    storage->size = MEMPAK_SIZE * 4;

}

static void open_fla_file(struct file_storage* storage)
{

        storage->data = saved_memory.flashram;
        storage->size = FLASHRAM_SIZE;
}

static void open_sra_file(struct file_storage* storage)
{
   
        storage->data = saved_memory.sram;
    storage->size = SRAM_SIZE;
}

static void open_eep_file(struct file_storage* storage)
{
  
        storage->data = saved_memory.eeprom;
        storage->size = EEPROM_MAX_SIZE;
}

static void load_dd_rom(uint8_t* rom, size_t* rom_size)
{
    char *dd_ipl_rom_filename = retro_dd_path_rom ? strdup(retro_dd_path_rom) : NULL;
    if (!dd_ipl_rom_filename && retro_dd_path_img) {
        const char *directory = NULL;
        environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &directory);
        if (directory && *directory)
            dd_ipl_rom_filename = formatstr("%s/IPL.n64", directory);
    }

    if ((dd_ipl_rom_filename == NULL) || (strlen(dd_ipl_rom_filename) == 0)) {
        goto no_dd;
    }

    struct file_storage dd_rom;
    memset(&dd_rom, 0, sizeof(dd_rom));

    if (open_rom_file_storage(&dd_rom, dd_ipl_rom_filename) != file_ok) {
        core_log(CORE_LOG_ERROR, "Failed to load DD IPL ROM: %s. Disabling 64DD", dd_ipl_rom_filename);
        goto no_dd;
    }

    core_log(CORE_LOG_INFO, "DD IPL ROM: %s", dd_ipl_rom_filename);

    /* load and swap DD IPL ROM */
    *rom_size = g_ifile_storage_ro.size(&dd_rom);
    if (*rom_size < 4 || *rom_size > 0x400000u) {
        close_file_storage(&dd_rom);
        *rom_size = 0;
        return;
    }
    memcpy(rom, g_ifile_storage_ro.data(&dd_rom), *rom_size);
    close_file_storage(&dd_rom);

    /* fetch 1st word to identify IPL ROM format */
    /* FIXME: use more robust ROM detection heuristic - do the same for regular ROMs */
    uint32_t pi_bsd_dom1_config = 0
        | ((uint32_t)rom[0] << 24)
        | ((uint32_t)rom[1] << 16)
        | ((uint32_t)rom[2] <<  8)
        | ((uint32_t)rom[3] <<  0);

    switch (pi_bsd_dom1_config)
    {
    case 0x80270740: /* Z64 - big endian */
        to_big_endian_buffer(rom, 4, *rom_size/4);
        break;

    case 0x40072780: /* N64 - little endian */
        to_little_endian_buffer(rom, 4, *rom_size/4);
        break;

    case 0x27804007: /* V64 - bi-endian */
        swap_buffer(rom, 2, *rom_size/2);
        break;

    default: /* unknown */
        core_log(CORE_LOG_ERROR, "Invalid DD IPL ROM: Disabling 64DD.");
        *rom_size = 0;
        return;
    }

    return;

no_dd:
    free(dd_ipl_rom_filename);
    *rom_size = 0;
}

extern char* retro_dd_path_img;
extern char* retro_dd_path_rom;
static void load_dd_disk(struct dd_disk* dd_disk, const struct storage_backend_interface** dd_idisk)
{
    /* ask the core loader for DD disk filename */
    char* dd_disk_filename = retro_dd_path_img ? strdup(retro_dd_path_img) : NULL;

    //printf("Load DD disk %s\n", dd_disk_filename);
    //fflush(stdout);

    /* handle the no disk case */
    if (dd_disk_filename == NULL || strlen(dd_disk_filename) == 0) {
        goto no_disk;
    }

    /* Get DD Disk size */
    size_t dd_size = 0;
    if (get_file_size(dd_disk_filename, &dd_size) != file_ok) {
        core_log(CORE_LOG_ERROR, "Can't get DD disk file size");
        goto no_disk;
    }

    struct file_storage* fstorage = malloc(sizeof(struct file_storage));
    struct file_storage* fstorage_save = malloc(sizeof(struct file_storage));
    if (fstorage == NULL || fstorage_save == NULL) {
        core_log(CORE_LOG_ERROR, "Failed to allocate DD file_storage");
        if (fstorage != NULL)      { free(fstorage);      fstorage = NULL; }
        if (fstorage_save != NULL) { free(fstorage_save); fstorage_save = NULL; }
        goto no_disk;
    }

    /* Determine disk save format */
    int save_format = 0; //ConfigGetParamInt(g_CoreConfig, "SaveDiskFormat");
    /* MAME disks only support full disk save */
    if (dd_size == MAME_FORMAT_DUMP_SIZE && save_format != 0) {
        core_log(CORE_LOG_WARNING, "MAME disks only support full disk save format, switching to full disk format !");
        save_format = 0;
    }

    /* Determine save file name */
    char* save_filename = get_dd_disk_save_path(dd_disk_filename, save_format);
    if (save_filename == NULL) {
        core_log(CORE_LOG_ERROR, "Failed to get DD save path, DD will be read-only.");
        save_format = -1;
    }

    /* Try loading *.{nd,d6}r file first (if SaveDiskFormat == 0) */
    if (save_format == 0)
    {
        if (open_rom_file_storage(fstorage, save_filename) != file_ok) {
            core_log(CORE_LOG_ERROR, "Failed to load DD Disk save: %s.", save_filename);

            /* Try loading regular disk file */
            if (open_rom_file_storage(fstorage, dd_disk_filename) != file_ok) {
                core_log(CORE_LOG_ERROR, "Failed to load DD Disk: %s.", dd_disk_filename);
                goto free_fstorage;
            }
        }
    }
    else
    {
        /* Try loading regular disk file */
        if (open_rom_file_storage(fstorage, dd_disk_filename) != file_ok) {
            core_log(CORE_LOG_ERROR, "Failed to load DD Disk: %s.", dd_disk_filename);
            goto free_fstorage;
        }
    }

    /* Force fstorage to point to save_filename, to redirect all writes to save file,
     * (and to avoid corrupting 64DD dump)
     * save_filename is now owned by fstorage.
     * dd_disk_filename is not owned anymore and must be freed individually.
     */
    fstorage->filename = save_filename;

    /* Scan disk to deduce disk format and other parameters and expand its size for D64 */
    unsigned int format = 0;
    unsigned int development = 0;
    size_t offset_sys = 0;
    size_t offset_id = 0;
    size_t offset_ram = 0;
    size_t size_ram = 0;
    uint8_t* new_data = scan_and_expand_disk_format(fstorage->data, fstorage->size, &format, &development, &offset_sys, &offset_id, &offset_ram, &size_ram);
    if (new_data == NULL) {
        core_log(CORE_LOG_ERROR, "Wrong disk format");
        goto wrong_disk_format;
    }
    else {
        fstorage->data = new_data;
    }

    /* Load RAM save data (if SaveDiskFormat == 1) */
    if (save_format == 1)
    {
        if (read_from_file(save_filename, &fstorage->data[offset_ram], size_ram) != file_ok)
        {
            core_log(CORE_LOG_ERROR, "Failed to load DD Disk RAM area (*.ram): %s.", save_filename);
        }
    }

    switch(save_format)
    {
    case 0: /* Full disk */
        *dd_idisk = &g_istorage_disk_full;
        fstorage_save->filename = save_filename;
        fstorage_save->data = fstorage->data;
        fstorage_save->size = fstorage->size;
        fstorage_save->first_access = 1;
        break;
    case 1: /* RAM only */
        *dd_idisk = &g_istorage_disk_ram_only;
        fstorage_save->filename = save_filename;
        fstorage_save->data = &fstorage->data[offset_ram];
        fstorage_save->size = size_ram;
        fstorage_save->first_access = 1;
        break;
    default: /* read only */
        *dd_idisk = &g_istorage_disk_read_only;
        free(fstorage_save);
        fstorage_save = NULL;
    }

    /* Setup dd_disk */
    dd_disk->storage = fstorage;
    dd_disk->istorage = &g_ifile_storage_ro;
    dd_disk->save_storage = fstorage_save;
    dd_disk->isave_storage = (save_format >= 0) ? &g_ifile_storage : NULL;
    dd_disk->format = format;
    dd_disk->development = development;
    dd_disk->offset_sys = offset_sys;
    dd_disk->offset_id = offset_id;
    dd_disk->offset_ram = offset_ram;

    /* Generate LBA conversion table */
    GenerateLBAToPhysTable(dd_disk);

    core_log(CORE_LOG_INFO, "DD Disk: %s - %zu - %s",
            dd_disk_filename,
            (*dd_idisk)->size(dd_disk),
            get_disk_format_name(format));

    uint32_t w = *(uint32_t*)(*dd_idisk)->data(dd_disk);
    if (w == DD_REGION_JP || w == DD_REGION_US || w == DD_REGION_DV) {
        core_log(CORE_LOG_WARNING, "Loading a saved disk");
    }

    free(dd_disk_filename);
    return;

wrong_disk_format:
    /* no need to close save_storage as it is a child of disk->storage */
    close_file_storage(fstorage);
free_fstorage:
    free(fstorage);
    free(fstorage_save);
no_disk:
    free(dd_disk_filename);
    *dd_idisk = NULL;
}

static void close_dd_disk(struct dd_disk* disk)
{
    if (disk->save_storage != NULL) {
        /* no need to close save_storage as it is a child of disk->storage */
        free(disk->save_storage);
        disk->save_storage = NULL;
    }

    if (disk->storage != NULL) {
        close_file_storage(disk->storage);
        free(disk->storage);
        disk->storage = NULL;
    }
}


struct gb_cart_data
{
    int control_id;
    struct file_storage rom_fstorage;
    struct file_storage ram_fstorage;
};

static struct gb_cart_data l_gb_carts_data[GAME_CONTROLLERS_COUNT];

static void init_gb_rom(void* opaque, void** storage, const struct storage_backend_interface** istorage)
{
    struct gb_cart_data* data = (struct gb_cart_data*)opaque;

    /* Ask the core loader for rom filename */
    char* rom_filename = retro_transferpak_rom_path ? strdup(retro_transferpak_rom_path) : NULL;

    /* Handle the no cart case */
    if (rom_filename == NULL || strlen(rom_filename) == 0) {
        goto no_cart;
    }

    /* Open ROM file */
    if (open_rom_file_storage(&data->rom_fstorage, rom_filename) != file_ok) {
        log_cb(RETRO_LOG_ERROR, "Failed to load ROM file: %s\n", rom_filename);
        goto no_cart;
    }

    log_cb(RETRO_LOG_INFO, "GB Loader ROM: %s - %zu\n",
            data->rom_fstorage.filename,
            data->rom_fstorage.size);

    /* init GB ROM storage */
    *storage = &data->rom_fstorage;
    *istorage = &g_ifile_storage_ro;
    return;

no_cart:
    free(rom_filename);
    *storage = NULL;
    *istorage = NULL;
}

static void release_gb_rom(void* opaque)
{
    struct gb_cart_data* data = (struct gb_cart_data*)opaque;

    close_file_storage(&data->rom_fstorage);

    memset(&data->rom_fstorage, 0, sizeof(data->rom_fstorage));
}

static void init_gb_ram(void* opaque, size_t ram_size, void** storage, const struct storage_backend_interface** istorage)
{
    struct gb_cart_data* data = (struct gb_cart_data*)opaque;

    /* Ask the core loader for ram filename */
    char* ram_filename = retro_transferpak_ram_path ? strdup(retro_transferpak_ram_path) : NULL;

    /* Handle the no RAM case
     * if NULL or empty string generate a filename
     */
    if (ram_filename == NULL || strlen(ram_filename) == 0) {
        free(ram_filename);
        ram_filename = get_gb_ram_path(namefrompath(data->rom_fstorage.filename), data->control_id+1);
    }

    /* Open RAM file
     * if file doesn't exists provide default content */
    int err = open_file_storage(&data->ram_fstorage, ram_size, ram_filename);
    if (err == file_open_error) {
        memset(data->ram_fstorage.data, 0, data->ram_fstorage.size);
        log_cb(RETRO_LOG_INFO, "Providing default RAM content\n");
    }
    else if (err == file_read_error) {
        log_cb(RETRO_LOG_WARN, "Size mismatch between expected RAM size and effective file size\n");
    }

    log_cb(RETRO_LOG_INFO, "GB Loader RAM: %s - %zu\n",
            data->ram_fstorage.filename ? data->ram_fstorage.filename : "<memory>",
            data->ram_fstorage.size);

    /* init GB RAM storage */
    *storage = &data->ram_fstorage;
    *istorage = &g_ifile_storage;
}

static void release_gb_ram(void* opaque)
{
    struct gb_cart_data* data = (struct gb_cart_data*)opaque;

    close_file_storage(&data->ram_fstorage);

    memset(&data->ram_fstorage, 0, sizeof(data->ram_fstorage));
}

void main_change_gb_cart(int control_id)
{
    struct transferpak* tpk = &g_dev.transferpaks[control_id];
    struct gb_cart* gb_cart = &g_dev.gb_carts[control_id];
    struct gb_cart_data* data = &l_gb_carts_data[control_id];

    /* reset gb_cart_data */
    memset(data, 0, sizeof(*data));
    data->control_id = control_id;

    init_gb_cart(gb_cart,
            data, init_gb_rom, release_gb_rom,
            data, init_gb_ram, release_gb_ram,
            NULL, &g_iclock_ctime_plus_delta,
            &data->control_id, &g_libretro_rumble_backend);

    if (gb_cart->read_gb_cart == NULL) {
        gb_cart = NULL;
    }

    change_gb_cart(tpk, gb_cart);

    if (tpk->gb_cart != NULL) {
        const uint8_t* rom_data = gb_cart->irom_storage->data(gb_cart->rom_storage);
        log_cb(RETRO_LOG_INFO, "Inserting GB cart %s into transferpak %u\n", rom_data + 0x134, control_id);
    }
    else {
        log_cb(RETRO_LOG_WARN, "Removing GB cart from transferpak %u\n", control_id);
    }
}


/*********************************************************************************************************
* emulation thread - runs the core
*/

unsigned int r4300_emumode;

struct file_storage eep;
    struct file_storage fla;
    struct file_storage sra;
    size_t dd_rom_size;
    struct dd_disk dd_disk;

    int control_ids[GAME_CONTROLLERS_COUNT];
    struct frontend_controller cin_compats[GAME_CONTROLLERS_COUNT];

    struct file_storage mpk_storages[GAME_CONTROLLERS_COUNT];
    struct file_storage mpk;

    /* XXX: select type of flashram from db */
    uint32_t flashram_type = MX29L1100_ID;

void main_request_accessory(unsigned port)
{
    if (g_EmulatorRunning && ROM_PARAMS.aleck64 == ALECK64_NONE && !Controls[port].RawData) {
        controller_request_pak_switch(&cin_compats[port], main_switch_accessory);
    }
}

void main_prerun(void)
{
    size_t i, k;
    uint32_t emumode;
    int32_t si_dma_duration;
    int32_t no_compiled_jump;
    int32_t randomize_interrupt;
    
    emumode = r4300_emumode;
    randomize_interrupt = 0; // We don't want this right now
    no_compiled_jump = 0;

    uint16_t eeprom_type = JDT_NONE;
    switch (ROM_SETTINGS.savetype) {
        case SAVETYPE_EEPROM_4K:
            eeprom_type = JDT_EEPROM_4K;
            break;
        case SAVETYPE_EEPROM_16K:
            eeprom_type = JDT_EEPROM_16K;
            break;
    }

    si_dma_duration = 0; /* Command-dependent SI timing. */

    /* do byte-swapping if it hasn't been done yet */
#if !defined(N64EMU_BIG_ENDIAN)
    if (g_RomWordsLittleEndian == 0)
    {
        swap_buffer((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), 4, g_rom_size/4);
        g_RomWordsLittleEndian = 1;
    }
#endif

    /* Standard Controller Paks and Rumble Paks can physically be inserted
     * regardless of whether the ROM database lists game support. */
    k = 0;
    if (ROM_SETTINGS.biopak) {
        l_pak_type_idx[ACCESSORY_BIO_PAK] = k;
        l_ipaks[k++] = &g_ibiopak;
    }
    l_pak_type_idx[ACCESSORY_MEMPAK] = k;
    l_ipaks[k++] = &g_imempak;
    l_pak_type_idx[ACCESSORY_RUMBLE_PAK] = k;
    l_pak_type_idx[ACCESSORY_RAW] = k;
    l_ipaks[k++] = &g_irumblepak;
    if (ROM_SETTINGS.transferpak) {
        l_pak_type_idx[ACCESSORY_TRANSFER_PAK] = k;
        l_ipaks[k++] = &g_itransferpak;
    }
    l_pak_type_idx[ACCESSORY_NONE] = k;
    l_ipaks[k] = NULL;

    if (!ROM_SETTINGS.biopak) {
        l_pak_type_idx[ACCESSORY_BIO_PAK] = k;
    }
    if (!ROM_SETTINGS.transferpak) {
        l_pak_type_idx[ACCESSORY_TRANSFER_PAK] = k;
    }

    /* open storage files, provide default content if not present */
    open_mpk_file(&mpk);
    open_eep_file(&eep);
    open_fla_file(&fla);
    open_sra_file(&sra);

    /* Load 64DD IPL ROM and Disk */
    const struct clock_backend_interface* dd_rtc_iclock = NULL;
    const struct storage_backend_interface* dd_idisk = NULL;
    memset(&dd_disk, 0, sizeof(dd_disk));

    dd_rom_size = 0;
    if (ROM_PARAMS.aleck64 == ALECK64_NONE && !ROM_PARAMS.ique_entry)
        load_dd_rom((uint8_t*)mem_base_u32(g_mem_base, MM_DD_ROM), &dd_rom_size);
    if (dd_rom_size > 0) {
        dd_rtc_iclock = &g_iclock_ctime_plus_delta;
        load_dd_disk(&dd_disk, &dd_idisk);
    }

    /* setup pif channel devices */
    void* joybus_devices[PIF_CHANNELS_COUNT];
    const struct joybus_device_interface* ijoybus_devices[PIF_CHANNELS_COUNT];

    memset(&g_dev.gb_carts, 0, GAME_CONTROLLERS_COUNT*sizeof(*g_dev.gb_carts));
    memset(&l_gb_carts_data, 0, GAME_CONTROLLERS_COUNT*sizeof(*l_gb_carts_data));
    memset(cin_compats, 0, GAME_CONTROLLERS_COUNT*sizeof(*cin_compats));

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        if (ROM_PARAMS.aleck64 != ALECK64_NONE && i >= 2) {
            joybus_devices[i] = NULL;
            ijoybus_devices[i] = NULL;
            continue;
        }

        //During netplay, we "trick" the input plugin
        //by replacing the regular control_id with the ID that is controlling the player during netplay
        control_ids[i] = i;

        /* if input plugin requests RawData let the input plugin do the channel device processing */
        if (Controls[i].RawData) {
            joybus_devices[i] = &control_ids[i];
            ijoybus_devices[i] = &g_libretro_joybus_backend;
        }
        /* otherwise let the core do the processing */
        else {
            /* select appropriate controller
             * FIXME: assume for now that only standard controller is compatible
             * Use the rom db to know if other peripherals are compatibles (VRU, mouse, train, ...)
             */
            const struct game_controller_flavor* cont_flavor =
                &g_standard_controller_flavor;

            joybus_devices[i] = &g_dev.controllers[i];
            ijoybus_devices[i] = &g_ijoybus_device_controller;

            cin_compats[i].control_id = (int)i;
            cin_compats[i].cont = &g_dev.controllers[i];
            cin_compats[i].tpk = &g_dev.transferpaks[i];

            l_gb_carts_data[i].control_id = (int)i;

            l_paks_idx[i] = l_pak_type_idx[ROM_PARAMS.aleck64 == ALECK64_NONE ? Controls[i].accessory : ACCESSORY_NONE];

            /* init all compatibles paks */
            for(k = 0; k < PAK_MAX_SIZE; ++k) {
                /* Bio Pak */
                if (l_ipaks[k] == &g_ibiopak) {
                    init_biopak(&g_dev.biopaks[i], 64);
                    l_paks[i][k] = &g_dev.biopaks[i];
                }
                /* Memory Pak */
                else if (l_ipaks[k] == &g_imempak) {
                    mpk_storages[i].data = mpk.data + i * MEMPAK_SIZE;
                    mpk_storages[i].size = MEMPAK_SIZE;
                    mpk_storages[i].filename = (void*)&mpk; /* OK for isubfile_storage */

                    init_mempak(&g_dev.mempaks[i], &mpk_storages[i], &g_ifile_storage_ro);
                    l_paks[i][k] = &g_dev.mempaks[i];
                }
                /* Rumble Pak */
                else if (l_ipaks[k] == &g_irumblepak) {
                    init_rumblepak(&g_dev.rumblepaks[i], &control_ids[i], &g_libretro_rumble_backend);
                    l_paks[i][k] = &g_dev.rumblepaks[i];
                }
                /* Transfer Pak */
                else if (l_ipaks[k] == &g_itransferpak) {

                    /* init GB cart */
                    init_gb_cart(&g_dev.gb_carts[i],
                            &l_gb_carts_data[i], init_gb_rom, release_gb_rom,
                            &l_gb_carts_data[i], init_gb_ram, release_gb_ram,
                            NULL, &g_iclock_ctime_plus_delta,
                            &l_gb_carts_data[i].control_id, &g_libretro_rumble_backend);

                    init_transferpak(&g_dev.transferpaks[i], (g_dev.gb_carts[i].read_gb_cart == NULL) ? NULL : &g_dev.gb_carts[i]);
                    l_paks[i][k] = &g_dev.transferpaks[i];

                    /* enable GB cart switch */
                    // cin_compats[i].gb_cart_switch_enabled = 1;
                }
                /* No Pak */
                else {
                    l_ipaks[k] = NULL;
                    l_paks[i][k] = NULL;
                    break;
                }
            }

            /* init game_controller */
            init_game_controller(&g_dev.controllers[i],
                    cont_flavor,
                    &cin_compats[i], &g_libretro_controller_backend,
                    l_paks[i][l_paks_idx[i]], l_ipaks[l_paks_idx[i]]);

            if (l_ipaks[l_paks_idx[i]] != NULL) {
                core_log(CORE_LOG_INFO, "Game controller %u (%s) has a %s plugged in",
                    (uint32_t) i, cont_flavor->name, l_ipaks[l_paks_idx[i]]->name);
            } else {
                core_log(CORE_LOG_INFO, "Game controller %u (%s) has nothing plugged in",
                    (uint32_t) i, cont_flavor->name);
            }
        }
    }

    for (i = GAME_CONTROLLERS_COUNT; i < PIF_CHANNELS_COUNT; ++i) {
        joybus_devices[i] = &g_dev.cart;
        ijoybus_devices[i] = &g_ijoybus_device_cart;
    }

#ifndef N64EMU_USF
    const bool reduced_rdram = ROM_PARAMS.aleck64 == ALECK64_MAGICAL_TETRIS ||
        (renderer_settings.disable_expansion_pak && ROM_PARAMS.aleck64 == ALECK64_NONE && !ROM_PARAMS.ique_entry);
    if (reduced_rdram)
        memset(mem_base_u32(g_mem_base, MM_RDRAM_DRAM + RDRAM_BASE_SIZE), 0, RDRAM_MAX_SIZE - RDRAM_BASE_SIZE);
#endif
    init_device(&g_dev,
                g_mem_base,
                ROM_PARAMS.aleck64,
                r4300_emumode,
                no_compiled_jump,
                randomize_interrupt,
                ROM_PARAMS.ique_entry ? ROM_PARAMS.ique_entry : g_start_address,
                &g_dev.ai, &g_libretro_audio_backend,
                si_dma_duration,
#ifdef N64EMU_USF
                n64emu_usf_rdram_size(),
#else
                reduced_rdram ? RDRAM_BASE_SIZE : RDRAM_MAX_SIZE,
#endif
                joybus_devices, ijoybus_devices,
                vi_clock_from_tv_standard(ROM_PARAMS.systemtype), vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype),
                NULL, &g_iclock_ctime_plus_delta,
                g_rom_size,
                eeprom_type,
                &eep, &g_ifile_storage_ro,
                flashram_type,
                &fla, &g_ifile_storage_ro,
                &sra, &g_ifile_storage_ro,
                NULL, dd_rtc_iclock,
                dd_rom_size,
                &dd_disk, dd_idisk);
    g_dev.mi.ique = ROM_PARAMS.ique_entry != 0;
#if defined(HAVE_PARALLEL_RSP) && !defined(N64EMU_USF)
    parallelRSPSetRdramSize((uint32_t)g_dev.rdram.dram_size);
#endif

    /* Open the selected built-in renderer. */
    renderer_open_content();



    g_EmulatorRunning = 1;


    poweron_device(&g_dev);
    pif_bootrom_hle_execute(&g_dev.r4300);

}

core_result main_run(void)
{
   if(!*r4300_stop(&g_dev.r4300))
   run_r4300(&g_dev.r4300, &g_dev.pi);
   return CORE_OK;
}

void main_stop(void)
{
    if (!g_EmulatorRunning)
        return;

    for (int i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        core_input_rumble(i, 0);
        if (!Controls[i].RawData && g_dev.gb_carts[i].read_gb_cart != NULL) {
            release_gb_rom(&l_gb_carts_data[i]);
            release_gb_ram(&l_gb_carts_data[i]);
        }
    }

#if 0
    close_file_storage(&sra);
    close_file_storage(&fla);
    close_file_storage(&eep);
    close_file_storage(&mpk);
#endif

    close_dd_disk(&dd_disk);

    /* Emulation stopped */
    native_rsp_close();
    renderer_close_content();

    // clean up
    g_EmulatorRunning = 0;

    /* note: this operation is asynchronous.  It may be called from a thread other than the
       main emulator thread, and may return before the emulator is completely stopped */


    core_log(CORE_LOG_STATUS, "Stopping emulation.");

    if (g_rom_pause)
    {
        g_rom_pause = 0;

    }

    stop_device(&g_dev);
}

core_result open_pif(const unsigned char* pifimage, unsigned int size)
{
    const unsigned char pif_ntsc_md5[] = {0x49, 0x21, 0xD5, 0xF2, 0x16, 0x5D, 0xEE, 0x6E, 0x24, 0x96, 0xF4, 0x38, 0x8C, 0x4C, 0x81, 0xDA};
    const unsigned char pif_pal_md5[]  = {0x2B, 0x6E, 0xEC, 0x58, 0x6F, 0xAA, 0x43, 0xF3, 0x46, 0x23, 0x33, 0xB8, 0x44, 0x83, 0x45, 0x54};

    uint32_t *dst32 = mem_base_u32(g_mem_base, MM_PIF_MEM);
    uint32_t *src32 = (uint32_t*) pifimage;
    MD5_CTX state;
    unsigned char digest[16];

    MD5_Init(&state);
    MD5_Update(&state, pifimage, size);
    MD5_Final(digest, &state);

    if (memcmp(digest, pif_ntsc_md5, 16) == 0)
        core_log(CORE_LOG_INFO, "Using NTSC PIF ROM");
    else if (memcmp(digest, pif_pal_md5, 16) == 0)
        core_log(CORE_LOG_INFO, "Using PAL PIF ROM");
    else
    {
        core_log(CORE_LOG_ERROR, "Invalid PIF ROM");
        return CORE_INVALID_INPUT;
    }

    for (unsigned int i = 0; i < size; i += 4)
        *dst32++ = big32(*src32++);

    g_start_address = UINT32_C(0xbfc00000);
    return CORE_OK;
}
