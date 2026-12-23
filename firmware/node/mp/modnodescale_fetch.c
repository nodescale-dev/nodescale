// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// nodescale._fetch: a data file from the gateway into the image slot, for an
// application to send on (data_fetch.h), such as another chip's firmware
// image. Private: the application's own modules use it, through
// their own checks of what the file is.

#include <string.h>

#include "py/mperrno.h"
#include "py/objstr.h"
#include "py/runtime.h"

#include "data_fetch.h"

// start(name): begin fetching; its outcome comes in state(). OSError(EINVAL)
// for a bad name, OSError(EBUSY) while one is being fetched.
static mp_obj_t fetch_start(mp_obj_t name_in)
{
  const char *name = mp_obj_str_get_str(name_in);
  size_t n = strlen(name);
  if (n == 0 || n >= DATA_FETCH_NAME_MAX || strchr(name, '/') != NULL) {
    mp_raise_OSError(MP_EINVAL);
  }
  if (!data_fetch_start(name)) {
    mp_raise_OSError(MP_EBUSY);
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(fetch_start_obj, fetch_start);

// state(): (state, pct, size, crc, why, name), state one of IDLE, FETCHING,
// READY, FAILED; name the file's, fetched or written over USB.
static mp_obj_t fetch_state(void)
{
  data_fetch_status_t st;
  data_fetch_status(&st);
  mp_obj_t items[6] = {
    MP_OBJ_NEW_SMALL_INT(st.state),
    MP_OBJ_NEW_SMALL_INT(st.pct),
    mp_obj_new_int_from_uint(st.size),
    mp_obj_new_int_from_uint(st.crc),
    mp_obj_new_str(st.why, strlen(st.why)),
    mp_obj_new_str(st.name, strlen(st.name)),
  };
  return mp_obj_new_tuple(6, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(fetch_state_obj, fetch_state);

// read(offset, n): n bytes of the READY file. OSError(EIO) when another
// download took the slot meanwhile (fetch it again); ValueError outside it.
static mp_obj_t fetch_read(mp_obj_t offset_in, mp_obj_t n_in)
{
  mp_int_t offset = mp_obj_get_int(offset_in);
  mp_int_t n = mp_obj_get_int(n_in);
  data_fetch_status_t st;
  data_fetch_status(&st);
  if (st.state != DATA_FETCH_READY || offset < 0 || n < 0 || (mp_uint_t)offset > st.size ||
      (mp_uint_t)n > st.size - (mp_uint_t)offset) {
    mp_raise_ValueError(MP_ERROR_TEXT("out of the file"));
  }
  vstr_t v;
  vstr_init_len(&v, (size_t)n);
  if (!data_fetch_read((uint32_t)offset, (uint8_t *)v.buf, (size_t)n)) {
    vstr_clear(&v);
    mp_raise_OSError(MP_EIO);
  }
  return mp_obj_new_bytes_from_vstr(&v);
}
static MP_DEFINE_CONST_FUN_OBJ_2(fetch_read_obj, fetch_read);

static mp_obj_t fetch_release(void)
{
  data_fetch_release();
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(fetch_release_obj, fetch_release);

static const mp_rom_map_elem_t fetch_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale_dot__fetch) },
  { MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&fetch_start_obj) },
  { MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&fetch_state_obj) },
  { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&fetch_read_obj) },
  { MP_ROM_QSTR(MP_QSTR_release), MP_ROM_PTR(&fetch_release_obj) },
  { MP_ROM_QSTR(MP_QSTR_IDLE), MP_ROM_INT(DATA_FETCH_IDLE) },
  { MP_ROM_QSTR(MP_QSTR_FETCHING), MP_ROM_INT(DATA_FETCH_FETCHING) },
  { MP_ROM_QSTR(MP_QSTR_READY), MP_ROM_INT(DATA_FETCH_READY) },
  { MP_ROM_QSTR(MP_QSTR_FAILED), MP_ROM_INT(DATA_FETCH_FAILED) },
};
static MP_DEFINE_CONST_DICT(fetch_globals, fetch_globals_table);

const mp_obj_module_t nodescale_fetch_module = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&fetch_globals,
};
