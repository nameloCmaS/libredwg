/*****************************************************************************/
/*  LibreDWG - free implementation of the DWG file format                    */
/*                                                                           */
/*  Copyright (C) 2026 Free Software Foundation, Inc.                        */
/*                                                                           */
/*  This library is free software, licensed under the terms of the GNU       */
/*  General Public License as published by the Free Software Foundation,     */
/*  either version 3 of the License, or (at your option) any later version.  */
/*  You should have received a copy of the GNU General Public License        */
/*  along with this program.  If not, see <http://www.gnu.org/licenses/>.    */
/*****************************************************************************/

/*
 * upconvert.c: when AutoCAD saves a drawing to an older release, it keeps
 * the data the older release has no fields for as round-trip data: EED,
 * the XRECORDs of the ACAD_XREC_ROUNDTRIP extension dictionary entries and
 * the named dictionaries of the header variables. AutoCAD restores the
 * fields from it when it opens the drawing. Do the same after reading a
 * DWG or DXF.
 */

#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#include "common.h"
#include "bits.h"
#include "dwg.h"
#include "decode.h"

#define DWG_LOGLEVEL loglevel
#include "logging.h"

BITCODE_H
dwg_find_tablehandle_silent (Dwg_Data *restrict dwg, const char *restrict name,
                             const char *restrict table);

enum upc_kind
{
  UPC_BD,
  UPC_BS,
  UPC_H,
  UPC_CMC
};

typedef struct
{
  const char *name;
  short code;
  enum upc_kind kind;
  size_t offset;
} Upc_Field;

#define HV(f) offsetof (Dwg_Header_Variables, f)
#define DS(f) offsetof (Dwg_Object_DIMSTYLE, f)

/* the entries of the ACAD_2007HEADERVARS_RT dictionary */
static const Upc_Field header_rt[] = {
  { "DIMFXL", 40, UPC_BD, HV (DIMFXL) },
  { "DIMJOGANG", 40, UPC_BD, HV (DIMJOGANG) },
  { "DIMTFILL", 70, UPC_BS, HV (DIMTFILL) },
  { "DIMLTYPE", 340, UPC_H, HV (DIMLTYPE) },
  { "DIMLTEX1", 340, UPC_H, HV (DIMLTEX1) },
  { "DIMLTEX2", 340, UPC_H, HV (DIMLTEX2) },
  { "INTERFERECOLOR", 1004, UPC_CMC, HV (INTERFERECOLOR) },
  { "INTERFEREOBJVS", 340, UPC_H, HV (INTERFEREOBJVS) },
  { "INTERFEREVPVS", 340, UPC_H, HV (INTERFEREVPVS) },
};

/* the ACAD_DSTYLE_* EED of a DIMSTYLE: 1070 code, then the value */
static const Upc_Field dimstyle_rt[] = {
  { "ACAD_DSTYLE_DIMTEXT_FILL", 376, UPC_BS, DS (DIMTFILL) },
  { "ACAD_DSTYLE_DIMTEXT_FILL", 377, UPC_CMC, DS (DIMTFILLCLR) },
  { "ACAD_DSTYLE_DIMEXT_LENGTH", 378, UPC_BD, DS (DIMFXL) },
  { "ACAD_DSTYLE_DIM_LINETYPE", 380, UPC_H, DS (DIMLTYPE) },
  { "ACAD_DSTYLE_DIM_EXT1_LINETYPE", 381, UPC_H, DS (DIMLTEX1) },
  { "ACAD_DSTYLE_DIM_EXT2_LINETYPE", 382, UPC_H, DS (DIMLTEX2) },
  { "ACAD_DSTYLE_DIMJOGGED_JOGANGLE_SYMBOL", 384, UPC_BD, DS (DIMJOGANG) },
};

/* An AcCmColor as binary data: size, version, then the method byte and the
   color, as the r2004+ DWG stores them. */
static void
upc_color (Dwg_Color *restrict color, const unsigned char *restrict data,
           const unsigned len)
{
  BITCODE_BL rgb;
  if (!data || len < 12)
    return;
  rgb = (BITCODE_BL)data[8] | (BITCODE_BL)data[9] << 8
        | (BITCODE_BL)data[10] << 16 | (BITCODE_BL)data[11] << 24;
  color->rgb = rgb;
  color->method = rgb >> 24;
  switch (color->method)
    {
    case 0xc0:
      color->index = 256;
      break;
    case 0xc1:
      color->index = 0;
      break;
    case 0xc3:
      color->index = rgb & 0xff;
      break;
    case 0xc2:
      color->index = dwg_find_color_index (rgb & 0xffffff);
      if (color->index == 256)
        color->index = bit_nearest_aci (rgb & 0xffffff);
      break;
    default:
      break;
    }
}

static void
upc_set (Dwg_Data *restrict dwg, void *restrict base,
         const Upc_Field *restrict f, const double d, const int i,
         const BITCODE_RLL ref, const unsigned char *restrict data,
         const unsigned len)
{
  char *p = (char *)base + f->offset;
  switch (f->kind)
    {
    case UPC_BD:
      *(BITCODE_BD *)p = d;
      LOG_TRACE ("upconvert %s: %f\n", f->name, d);
      break;
    case UPC_BS:
      *(BITCODE_BS *)p = (BITCODE_BS)i;
      LOG_TRACE ("upconvert %s: %d\n", f->name, i);
      break;
    case UPC_H:
      *(BITCODE_H *)p = dwg_add_handleref (dwg, 5, ref, NULL);
      LOG_TRACE ("upconvert %s: " FORMAT_RLLx "\n", f->name, ref);
      break;
    case UPC_CMC:
      upc_color ((Dwg_Color *)p, data, len);
      LOG_TRACE ("upconvert %s: 0x%x\n", f->name, ((Dwg_Color *)p)->rgb);
      break;
    default:
      break;
    }
}

static bool
rb_is (const Dwg_Resbuf *restrict rb, const short type,
       const char *restrict str)
{
  if (!rb || rb->type != type)
    return false;
  if (rb->value.str.is_tu)
    return rb->value.str.u.wdata && bit_eq_TU (str, rb->value.str.u.wdata);
  return rb->value.str.u.data && strEQ (rb->value.str.u.data, str);
}

static bool
eed_is (const Dwg_Eed_Data *restrict data, const char *restrict str)
{
  const size_t len = strlen (str);
  if (!data || data->code != 0 || data->u.eed_0.length != len)
    return false;
  if (data->u.eed_0.is_tu)
    {
      for (size_t i = 0; i < len; i++)
        if (data->u.eed_0_r2007.string[i] != (DWGCHAR)str[i])
          return false;
      return true;
    }
  return memcmp (data->u.eed_0.string, str, len) == 0;
}

static BITCODE_RLL
upc_appid (Dwg_Data *restrict dwg, const char *restrict name)
{
  BITCODE_H ref = dwg_find_tablehandle_silent (dwg, name, "APPID");
  return ref ? ref->absolute_ref : 0;
}

/* The XRECORD data of the ACAD_XREC_ROUNDTRIP entry of the extension
   dictionary. */
static Dwg_Resbuf *
upc_roundtrip_xrecord (Dwg_Data *restrict dwg, BITCODE_H xdic)
{
  BITCODE_H ref;
  Dwg_Object *xrec;
  if (!xdic || !xdic->absolute_ref)
    return NULL;
  ref = dwg_find_dicthandle (dwg, xdic, "ACAD_XREC_ROUNDTRIP");
  xrec = ref ? dwg_ref_object (dwg, ref) : NULL;
  if (!xrec || xrec->fixedtype != DWG_TYPE_XRECORD || !xrec->tio.object
      || !xrec->tio.object->tio.XRECORD)
    return NULL;
  return xrec->tio.object->tio.XRECORD->xdata;
}

/* The value after the 102 marker of a section of round-trip data. */
static const Dwg_Resbuf *
upc_section (const Dwg_Resbuf *restrict rb, const char *restrict name)
{
  for (; rb; rb = rb->nextrb)
    if (rb_is (rb, 102, name))
      return rb->nextrb;
  return NULL;
}

/* The item of a DICTIONARY, the key case-insensitive. */
static Dwg_Object *
upc_dict_item (Dwg_Data *restrict dwg, const BITCODE_RLL dict,
               const char *restrict name)
{
  Dwg_Object *obj = dict ? dwg_resolve_handle (dwg, dict) : NULL;
  Dwg_Object_DICTIONARY *_obj;
  if (!obj || obj->fixedtype != DWG_TYPE_DICTIONARY || !obj->tio.object
      || !(_obj = obj->tio.object->tio.DICTIONARY) || !_obj->texts
      || !_obj->itemhandles)
    return NULL;
  for (BITCODE_BL i = 0; i < _obj->numitems; i++)
    {
      char *u8;
      int eq;
      if (!_obj->texts[i] || !_obj->itemhandles[i])
        continue;
      u8 = bit_T_to_utf8 (_obj->texts[i]);
      eq = u8 && !strcasecmp (u8, name);
      bit_free_T_utf8 (u8, _obj->texts[i]);
      if (eq)
        return dwg_resolve_handle (dwg, _obj->itemhandles[i]->absolute_ref);
    }
  return NULL;
}

static Dwg_Object *
upc_nod_item (Dwg_Data *restrict dwg, const char *restrict name)
{
  BITCODE_H nod = dwg->header_vars.DICTIONARY_NAMED_OBJECT;
  Dwg_Object *first;
  if (nod && nod->absolute_ref)
    return upc_dict_item (dwg, nod->absolute_ref, name);
  first = dwg_get_first_object (dwg, DWG_TYPE_DICTIONARY);
  return first ? upc_dict_item (dwg, first->handle.value, name) : NULL;
}

static BITCODE_H
upc_visualstyle (Dwg_Data *restrict dwg, const char *restrict name)
{
  Dwg_Object *dict = upc_nod_item (dwg, "ACAD_VISUALSTYLE");
  Dwg_Object *vs = dict ? upc_dict_item (dwg, dict->handle.value, name) : NULL;
  return vs ? dwg_add_handleref (dwg, 5, vs->handle.value, NULL) : NULL;
}

static BITCODE_H
upc_ref (Dwg_Data *restrict dwg, const BITCODE_H ref)
{
  return ref && ref->absolute_ref
             ? dwg_add_handleref (dwg, 5, ref->absolute_ref, NULL)
             : NULL;
}

static void
upconvert_header_vars (Dwg_Data *restrict dwg)
{
  Dwg_Header_Variables *hv = &dwg->header_vars;
  Dwg_Object *obj = hv->DIMSTYLE ? dwg_ref_object (dwg, hv->DIMSTYLE) : NULL;
  Dwg_Object_DICTIONARY *_obj;
  if (obj && obj->fixedtype == DWG_TYPE_DIMSTYLE && obj->tio.object
      && obj->tio.object->tio.DIMSTYLE)
    {
      const Dwg_Object_DIMSTYLE *ds = obj->tio.object->tio.DIMSTYLE;
      hv->DIMFXL = ds->DIMFXL;
      hv->DIMJOGANG = ds->DIMJOGANG;
      hv->DIMTFILL = ds->DIMTFILL;
      hv->DIMTFILLCLR = ds->DIMTFILLCLR;
      hv->DIMLTYPE = upc_ref (dwg, ds->DIMLTYPE);
      hv->DIMLTEX1 = upc_ref (dwg, ds->DIMLTEX1);
      hv->DIMLTEX2 = upc_ref (dwg, ds->DIMLTEX2);
    }
  // the defaults AutoCAD gives the variables new in R2007
  if (hv->DIMFXL == 0.0)
    hv->DIMFXL = 1.0;
  if (hv->DIMJOGANG == 0.0)
    hv->DIMJOGANG = M_PI / 4;
  if (!hv->INTERFERECOLOR.index && !hv->INTERFERECOLOR.rgb)
    {
      hv->INTERFERECOLOR.index = 1;
      hv->INTERFERECOLOR.method = 0xc3;
      hv->INTERFERECOLOR.rgb = 0xc3000001;
    }
  if (!hv->INTERFEREOBJVS)
    hv->INTERFEREOBJVS = upc_visualstyle (dwg, "Realistic");
  if (!hv->INTERFEREVPVS)
    hv->INTERFEREVPVS = upc_visualstyle (dwg, "Wireframe");

  obj = upc_nod_item (dwg, "ACAD_2007HEADERVARS_RT");
  if (!obj || obj->fixedtype != DWG_TYPE_DICTIONARY || !obj->tio.object
      || !(_obj = obj->tio.object->tio.DICTIONARY) || !_obj->texts
      || !_obj->itemhandles)
    return;
  for (BITCODE_BL i = 0; i < _obj->numitems; i++)
    {
      Dwg_Object *xrec = _obj->itemhandles[i]
                             ? dwg_ref_object (dwg, _obj->itemhandles[i])
                             : NULL;
      const Dwg_Resbuf *rb;
      if (!xrec || xrec->fixedtype != DWG_TYPE_XRECORD || !xrec->tio.object
          || !xrec->tio.object->tio.XRECORD || !_obj->texts[i])
        continue;
      rb = xrec->tio.object->tio.XRECORD->xdata;
      if (!rb)
        continue;
      for (int j = 0; j < ARRAY_SIZE (header_rt); j++)
        if (bit_eq_T (_obj->texts[i], header_rt[j].name)
            && rb->type == header_rt[j].code)
          upc_set (dwg, &dwg->header_vars, &header_rt[j], rb->value.dbl,
                   rb->value.i16, rb->value.absref,
                   (const unsigned char *)rb->value.str.u.data,
                   rb->value.str.size);
    }
}

static void
upconvert_DIMSTYLE (Dwg_Data *restrict dwg, Dwg_Object *restrict obj,
                    const BITCODE_RLL *restrict apps)
{
  Dwg_Object_Object *oo = obj->tio.object;
  Dwg_Object_DIMSTYLE *_obj = oo->tio.DIMSTYLE;
  BITCODE_RLL app = 0;
  short code = 0;
  // the defaults AutoCAD gives the fields new in R2007
  if (_obj->DIMFXL == 0.0)
    _obj->DIMFXL = 1.0;
  if (_obj->DIMJOGANG == 0.0)
    _obj->DIMJOGANG = M_PI / 4;
  for (BITCODE_BL i = 0; i < oo->num_eed; i++)
    {
      const Dwg_Eed_Data *data = oo->eed[i].data;
      bool known = false;
      if (oo->eed[i].size)
        app = oo->eed[i].handle.value;
      for (int j = 0; j < ARRAY_SIZE (dimstyle_rt); j++)
        known |= app && app == apps[j];
      if (!known || !data)
        continue;
      if (data->code == 70 && !code)
        {
          code = (short)data->u.eed_70.rs;
          continue;
        }
      for (int j = 0; j < ARRAY_SIZE (dimstyle_rt); j++)
        if (dimstyle_rt[j].code == code && app == apps[j])
          upc_set (dwg, _obj, &dimstyle_rt[j], data->u.eed_40.real,
                   data->u.eed_70.rs, data->u.eed_5.entity,
                   data->code == 4 ? data->u.eed_4.data : NULL,
                   data->code == 4 ? data->u.eed_4.length : 0);
      code = 0;
    }
}

/* The AcadAnnotative EED: 1000 AnnotativeData, 1002 {, 1070 1, 1070 the
   annotative flag, 1002 }. Before R2010 AutoCAD writes the flag of an
   annotative entity as 0. */
static bool
upc_is_annotative (const Dwg_Object_Entity *restrict ent,
                   const BITCODE_RLL annotative,
                   const Dwg_Version_Type version)
{
  BITCODE_RLL app = 0;
  int n = 0;
  for (BITCODE_BL i = 0; annotative && i < ent->num_eed; i++)
    {
      const Dwg_Eed_Data *data = ent->eed[i].data;
      if (ent->eed[i].size)
        app = ent->eed[i].handle.value;
      if (app == annotative && data && data->code == 70 && ++n == 2)
        return data->u.eed_70.rs != 0 || version < R_2010;
    }
  return false;
}

/* The ACAD EED 1000 ACAD_MTEXT_COLUMN_INFO_BEGIN, pairs of a 1070 code and
   its value, 1000 ACAD_MTEXT_COLUMN_INFO_END. */
static void
upconvert_MTEXT (Dwg_Object *restrict obj, const BITCODE_RLL acad,
                 const BITCODE_RLL annotative)
{
  Dwg_Object_Entity *ent = obj->tio.entity;
  Dwg_Entity_MTEXT *_obj = ent->tio.MTEXT;
  BITCODE_RLL app = 0;
  bool in = false;
  short code = 0;
  BITCODE_BL count = 0, num_heights = 0;
  if (_obj->column_type)
    return;
  for (BITCODE_BL i = 0; i < ent->num_eed; i++)
    {
      const Dwg_Eed_Data *data = ent->eed[i].data;
      if (ent->eed[i].size)
        app = ent->eed[i].handle.value;
      if (app != acad || !data)
        continue;
      if (!in)
        {
          in = eed_is (data, "ACAD_MTEXT_COLUMN_INFO_BEGIN");
          continue;
        }
      if (eed_is (data, "ACAD_MTEXT_COLUMN_INFO_END"))
        break;
      if (code == 50 && data->code == 40)
        {
          if (_obj->column_heights && num_heights < _obj->num_column_heights)
            _obj->column_heights[num_heights++] = data->u.eed_40.real;
          continue;
        }
      if (data->code == 70 && !code)
        {
          code = (short)data->u.eed_70.rs;
          continue;
        }
      switch (code)
        {
        case 75:
          _obj->column_type = data->u.eed_70.rs;
          break;
        case 76:
          count = data->u.eed_70.rs;
          break;
        case 78:
          _obj->flow_reversed = data->u.eed_70.rs ? 1 : 0;
          break;
        case 79:
          _obj->auto_height = data->u.eed_70.rs ? 1 : 0;
          break;
        case 48:
          _obj->column_width = data->u.eed_40.real;
          break;
        case 49:
          _obj->gutter = data->u.eed_40.real;
          break;
        case 50:
          free (_obj->column_heights);
          _obj->num_column_heights = data->u.eed_70.rs;
          _obj->column_heights
              = _obj->num_column_heights
                    ? (BITCODE_BD *)calloc (_obj->num_column_heights,
                                            sizeof (BITCODE_BD))
                    : NULL;
          if (!_obj->column_heights)
            _obj->num_column_heights = 0;
          continue; // the heights follow
        default:
          break;
        }
      code = 0;
    }
  if (!_obj->column_type)
    return;
  if (_obj->column_type == 1)
    _obj->numfragments = count;
  // the columns of an annotative MTEXT are in its context data
  if (upc_is_annotative (ent, annotative, obj->parent->header.version))
    return;
  _obj->is_not_annotative = 1;
  _obj->default_flag = 1;
  LOG_TRACE ("upconvert MTEXT " FORMAT_HV " columns: %u\n", obj->handle.value,
             (unsigned)_obj->column_type);
}

static void
upconvert_shadeplot (Dwg_Data *restrict dwg, Dwg_Object *restrict obj)
{
  const Dwg_Resbuf *rb, *v;
  if (obj->fixedtype == DWG_TYPE_VIEWPORT)
    {
      Dwg_Entity_VIEWPORT *_obj = obj->tio.entity->tio.VIEWPORT;
      rb = upc_roundtrip_xrecord (dwg, obj->tio.entity->xdicobjhandle);
      if ((v = upc_section (rb, "SHADEPLOT")) && v->type == 70)
        _obj->shadeplot_mode = v->value.i16;
    }
  else
    {
      Dwg_Object_PLOTSETTINGS *_obj
          = obj->fixedtype == DWG_TYPE_LAYOUT
                ? &obj->tio.object->tio.LAYOUT->plotsettings
                : obj->tio.object->tio.PLOTSETTINGS;
      rb = upc_roundtrip_xrecord (dwg, obj->tio.object->xdicobjhandle);
      if ((v = upc_section (rb, "SHADEPLOT")) && v->type == 70)
        _obj->shadeplot_type = v->value.i16;
      if ((v = upc_section (rb, "SHADEPLOTRESLEVEL")) && v->type == 70)
        _obj->shadeplot_reslevel = v->value.i16;
      if ((v = upc_section (rb, "SHADEPLOTCUSTOMDPI")) && v->type == 70)
        _obj->shadeplot_customdpi = v->value.i16;
    }
}

void
dwg_upconvert (Dwg_Data *restrict dwg)
{
  const Dwg_Version_Type version = dwg->header.version;
  BITCODE_RLL apps[ARRAY_SIZE (dimstyle_rt)];
  BITCODE_RLL acad, annotative;
  if (version < R_13b1 || version >= R_2018)
    return;
  loglevel = dwg->opts & DWG_OPTS_LOGLEVEL;
  for (int j = 0; j < ARRAY_SIZE (dimstyle_rt); j++)
    apps[j] = version < R_2007 ? upc_appid (dwg, dimstyle_rt[j].name) : 0;
  acad = upc_appid (dwg, "ACAD");
  annotative = upc_appid (dwg, "AcadAnnotative");
  for (BITCODE_BL i = 0; i < dwg->num_objects; i++)
    {
      Dwg_Object *obj = &dwg->object[i];
      if (obj->supertype == DWG_SUPERTYPE_ENTITY ? !obj->tio.entity
                                                 : !obj->tio.object)
        continue;
      switch (obj->fixedtype)
        {
        case DWG_TYPE_DIMSTYLE:
          if (version < R_2007 && obj->tio.object->tio.DIMSTYLE)
            upconvert_DIMSTYLE (dwg, obj, apps);
          break;
        case DWG_TYPE_MTEXT:
          if (acad && obj->tio.entity->tio.MTEXT)
            upconvert_MTEXT (obj, acad, annotative);
          break;
        case DWG_TYPE_LAYOUT:
        case DWG_TYPE_PLOTSETTINGS:
          if (version < R_2004 && obj->tio.object->tio.LAYOUT)
            upconvert_shadeplot (dwg, obj);
          break;
        case DWG_TYPE_VIEWPORT:
          if (version < R_2004 && obj->tio.entity->tio.VIEWPORT)
            upconvert_shadeplot (dwg, obj);
          break;
        default:
          break;
        }
    }
  // after the DIMSTYLEs, for the current one
  if (version < R_2007)
    upconvert_header_vars (dwg);
}
