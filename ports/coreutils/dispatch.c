#include "silt-system.h"

int silt_echo_main(int argc, char** argv);
int silt_basename_main(int argc, char** argv);
int silt_dirname_main(int argc, char** argv);

int silt_cat_main(int argc, char** argv);
int silt_head_main(int argc, char** argv);

int silt_tail_main(int argc, char** argv);
int silt_wc_main(int argc, char** argv);

int silt_pwd_main(int argc, char** argv);
int silt_printenv_main(int argc, char** argv);
int silt_yes_main(int argc, char** argv);

int silt_env_main(int argc, char** argv);
int silt_sleep_main(int argc, char** argv);
int silt_cut_main(int argc, char** argv);
int silt_tr_main(int argc, char** argv);
int silt_uniq_main(int argc, char** argv);
int silt_tee_main(int argc, char** argv);
int silt_base64_main(int argc, char** argv);
int silt_sha256sum_main(int argc, char** argv);

int silt_mktemp_main(int argc, char** argv);
int silt_comm_main(int argc, char** argv);
int silt_paste_main(int argc, char** argv);
int silt_fold_main(int argc, char** argv);
int silt_expand_main(int argc, char** argv);
int silt_unexpand_main(int argc, char** argv);
int silt_join_main(int argc, char** argv);
int silt_sha512sum_main(int argc, char** argv);

int silt_printf_main(int argc, char** argv);
int silt_seq_main(int argc, char** argv);
int silt_date_main(int argc, char** argv);
int silt_sort_main(int argc, char** argv);

int silt_mkdir_main(int argc, char** argv);
int silt_rmdir_main(int argc, char** argv);
int silt_touch_main(int argc, char** argv);
int silt_sync_main(int argc, char** argv);
int silt_rm_main(int argc, char** argv);
int silt_ls_main(int argc, char** argv);
int silt_cp_main(int argc, char** argv);
int silt_mv_main(int argc, char** argv);
int silt_chmod_main(int argc, char** argv);
int silt_stat_main(int argc, char** argv);

int main(int argc, char** argv) {
    if (argc < 1 || !argv[0]) return 1;
    set_program_name(argv[0]);
    if (strcmp(program_name, "coreutils") == 0 && argc > 1) {
        argc--;
        argv++;
        set_program_name(argv[0]);
    }
    if (strcmp(program_name, "echo") == 0) return silt_echo_main(argc, argv);
    if (strcmp(program_name, "basename") == 0) return silt_basename_main(argc, argv);
    if (strcmp(program_name, "dirname") == 0) return silt_dirname_main(argc, argv);
    if (strcmp(program_name, "cat") == 0) return silt_cat_main(argc, argv);
    if (strcmp(program_name, "head") == 0) return silt_head_main(argc, argv);
    if (strcmp(program_name, "tail") == 0) return silt_tail_main(argc, argv);
    if (strcmp(program_name, "wc") == 0) return silt_wc_main(argc, argv);
    if (strcmp(program_name, "pwd") == 0) return silt_pwd_main(argc, argv);
    if (strcmp(program_name, "printenv") == 0) return silt_printenv_main(argc, argv);
    if (strcmp(program_name, "yes") == 0) return silt_yes_main(argc, argv);
    if (strcmp(program_name, "env") == 0) return silt_env_main(argc, argv);
    if (strcmp(program_name, "sleep") == 0) return silt_sleep_main(argc, argv);
    if (strcmp(program_name, "cut") == 0) return silt_cut_main(argc, argv);
    if (strcmp(program_name, "tr") == 0) return silt_tr_main(argc, argv);
    if (strcmp(program_name, "uniq") == 0) return silt_uniq_main(argc, argv);
    if (strcmp(program_name, "tee") == 0) return silt_tee_main(argc, argv);
    if (strcmp(program_name, "base64") == 0) return silt_base64_main(argc, argv);
    if (strcmp(program_name, "sha256sum") == 0) return silt_sha256sum_main(argc, argv);
    if (strcmp(program_name, "mktemp") == 0) return silt_mktemp_main(argc, argv);
    if (strcmp(program_name, "comm") == 0) return silt_comm_main(argc, argv);
    if (strcmp(program_name, "paste") == 0) return silt_paste_main(argc, argv);
    if (strcmp(program_name, "fold") == 0) return silt_fold_main(argc, argv);
    if (strcmp(program_name, "expand") == 0) return silt_expand_main(argc, argv);
    if (strcmp(program_name, "unexpand") == 0) return silt_unexpand_main(argc, argv);
    if (strcmp(program_name, "join") == 0) return silt_join_main(argc, argv);
    if (strcmp(program_name, "sha512sum") == 0) return silt_sha512sum_main(argc, argv);
    if (strcmp(program_name, "printf") == 0) return silt_printf_main(argc, argv);
    if (strcmp(program_name, "seq") == 0) return silt_seq_main(argc, argv);
    if (strcmp(program_name, "date") == 0) return silt_date_main(argc, argv);
    if (strcmp(program_name, "sort") == 0) return silt_sort_main(argc, argv);
    if (strcmp(program_name, "mkdir") == 0) return silt_mkdir_main(argc, argv);
    if (strcmp(program_name, "rmdir") == 0) return silt_rmdir_main(argc, argv);
    if (strcmp(program_name, "touch") == 0) return silt_touch_main(argc, argv);
    if (strcmp(program_name, "sync") == 0) return silt_sync_main(argc, argv);
    if (strcmp(program_name, "rm") == 0) return silt_rm_main(argc, argv);
    if (strcmp(program_name, "ls") == 0) return silt_ls_main(argc, argv);
    if (strcmp(program_name, "cp") == 0) return silt_cp_main(argc, argv);
    if (strcmp(program_name, "mv") == 0) return silt_mv_main(argc, argv);
    if (strcmp(program_name, "chmod") == 0) return silt_chmod_main(argc, argv);
    if (strcmp(program_name, "stat") == 0) return silt_stat_main(argc, argv);
    error(0, 0, "available commands: echo basename dirname cat head tail wc pwd printenv yes env sleep cut tr uniq tee base64 sha256sum mktemp comm paste fold expand unexpand join sha512sum printf seq date sort mkdir rmdir touch sync rm ls cp mv chmod stat");
    return 1;
}
