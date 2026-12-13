#ifndef AFE_SKILL_INPUT_H
#define AFE_SKILL_INPUT_H
#include <stdbool.h>
#include <stddef.h>

void afe_skill_norm_ext(char *out, size_t cap, const char *ext);
void afe_skill_item_ext(char *out, size_t cap, const char *name);
const char *afe_skill_image_mime(const char *ext);
bool afe_skill_read_image(const char *path, const char *ext, char **out, char *err, size_t errcap);
bool afe_skill_read_image_fd(int fd, const char *ext, char **out, char *err, size_t errcap);   /* 描述符由调用方开、核对、关 */
bool afe_skill_read_text(const char *path, char **out, size_t *out_n, bool *binary, char *err, size_t errcap);
bool afe_skill_read_dirlisting(const char *path, char **out, char *err, size_t errcap);
#endif
