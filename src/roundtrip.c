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
 * roundtrip.c: when AutoCAD saves a drawing to an older release, it keeps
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
#include "dwg_api.h"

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
  double def;     // AutoCAD's default, a color as its index
  const char *vs; // the default visual style
} Upc_Field;

#define HV(f) offsetof (Dwg_Header_Variables, f)
#define DS(f) offsetof (Dwg_Object_DIMSTYLE, f)

/* the entries of the ACAD_2007HEADERVARS_RT dictionary */
static const Upc_Field header_rt[] = {
  { "DIMFXL", 40, UPC_BD, HV (DIMFXL), 1.0, NULL },
  { "DIMJOGANG", 40, UPC_BD, HV (DIMJOGANG), M_PI / 4, NULL },
  { "DIMTFILL", 70, UPC_BS, HV (DIMTFILL), 0, NULL },
  { "DIMLTYPE", 340, UPC_H, HV (DIMLTYPE), 0, NULL },
  { "DIMLTEX1", 340, UPC_H, HV (DIMLTEX1), 0, NULL },
  { "DIMLTEX2", 340, UPC_H, HV (DIMLTEX2), 0, NULL },
  { "INTERFERECOLOR", 1004, UPC_CMC, HV (INTERFERECOLOR), 1, NULL },
  { "INTERFEREOBJVS", 340, UPC_H, HV (INTERFEREOBJVS), 0, "Realistic" },
  { "INTERFEREVPVS", 340, UPC_H, HV (INTERFEREVPVS), 0, "Wireframe" },
};

/* the ACAD_DSTYLE_* EED of a DIMSTYLE: 1070 code, then the value, in
   AutoCAD's order */
static const Upc_Field dimstyle_rt[] = {
  { "ACAD_DSTYLE_DIMEXT_LENGTH", 378, UPC_BD, DS (DIMFXL), 1.0, NULL },
  { "ACAD_DSTYLE_DIMJOGGED_JOGANGLE_SYMBOL", 384, UPC_BD, DS (DIMJOGANG),
    M_PI / 4, NULL },
  { "ACAD_DSTYLE_DIMTEXT_FILL", 376, UPC_BS, DS (DIMTFILL), 0, NULL },
  { "ACAD_DSTYLE_DIMTEXT_FILL", 377, UPC_CMC, DS (DIMTFILLCLR), 0, NULL },
  { "ACAD_DSTYLE_DIM_LINETYPE", 380, UPC_H, DS (DIMLTYPE), 0, NULL },
  { "ACAD_DSTYLE_DIM_EXT1_LINETYPE", 381, UPC_H, DS (DIMLTEX1), 0, NULL },
  { "ACAD_DSTYLE_DIM_EXT2_LINETYPE", 382, UPC_H, DS (DIMLTEX2), 0, NULL },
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

/* A hard pointer, with its object for the DXF writer */
static BITCODE_H
upc_handleref (Dwg_Data *restrict dwg, const BITCODE_RLL absref)
{
  BITCODE_H ref = dwg_add_handleref (dwg, 5, absref, NULL);
  if (ref)
    ref->obj = dwg_resolve_handle_silent (dwg, absref);
  return ref;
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
      *(BITCODE_H *)p = upc_handleref (dwg, ref);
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
  return vs ? upc_handleref (dwg, vs->handle.value) : NULL;
}

static BITCODE_H
upc_ref (Dwg_Data *restrict dwg, const BITCODE_H ref)
{
  return ref && ref->absolute_ref ? upc_handleref (dwg, ref->absolute_ref)
                                  : NULL;
}

static void
upconvert_header_vars_r2007 (Dwg_Data *restrict dwg)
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
      if ((v = upc_section (rb, "VISUALSTYLE")) && v->type == 340)
        _obj->visualstyle = upc_handleref (dwg, v->value.absref);
      if ((v = upc_section (rb, "GRIDMAJOR")) && v->type == 70)
        _obj->grid_major = v->value.i16;
      if ((v = upc_section (rb, "DEFAULTLIGHTING")) && v->type == 280)
        _obj->use_default_lights = v->value.i8 ? 1 : 0;
      if ((v = upc_section (rb, "DEFAULTLIGHTINGTYPE")) && v->type == 70)
        _obj->default_lighting_type = (BITCODE_RC)v->value.i16;
      if ((v = upc_section (rb, "BRIGHTNESS")) && v->type == 141)
        _obj->brightness = v->value.dbl;
      if ((v = upc_section (rb, "CONTRAST")) && v->type == 142)
        _obj->contrast = v->value.dbl;
      if (!_obj->visualstyle)
        _obj->visualstyle
            = obj->tio.entity->has_full_visualstyle
                  ? upc_ref (dwg, obj->tio.entity->full_visualstyle)
                  : upc_visualstyle (dwg, "2dWireframe");
      if (!_obj->ambient_color.index && !_obj->ambient_color.rgb)
        {
          _obj->ambient_color.index = 250;
          _obj->ambient_color.rgb = 0xc2333333;
          _obj->ambient_color.method = (Dwg_Color_Method)0xc2;
        }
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

/* The item after an item of the same EED. */
static const Dwg_Eed_Data *
upc_eed_next (const Dwg_Object_Entity *restrict ent, const BITCODE_BL i,
              const BITCODE_RC code)
{
  const Dwg_Eed_Data *data = i + 1 < ent->num_eed && !ent->eed[i + 1].size
                                 ? ent->eed[i + 1].data
                                 : NULL;
  return data && data->code == code ? data : NULL;
}

/* The ACAD EED of the entity fields: 1000 RTTcAl, 1070 the color flags and
   index, 1071 the rgb, 1000 the name; 1000 RTMaterial, 1005 the material;
   1000 RTVisualStyle, 1005 the visual style. */
static void
upconvert_entity (Dwg_Data *restrict dwg, Dwg_Object_Entity *restrict ent,
                  const BITCODE_RLL acad)
{
  const Dwg_Version_Type version = dwg->header.version;
  BITCODE_RLL app = 0;
  for (BITCODE_BL i = 0; i < ent->num_eed; i++)
    {
      const Dwg_Eed_Data *data = ent->eed[i].data, *v, *w;
      if (ent->eed[i].size)
        app = ent->eed[i].handle.value;
      if (app != acad || !data || data->code != 0)
        continue;
      if (version < R_2004 && eed_is (data, "RTTcAl")
          && (v = upc_eed_next (ent, i, 70))
          && (w = upc_eed_next (ent, i + 1, 71)) && v->u.eed_70.rs & 0x8000)
        {
          ent->color.index = v->u.eed_70.rs & 0x1ff;
          ent->color.flag = 0x80;
          ent->color.rgb = w->u.eed_71.rl;
          ent->color.method = (Dwg_Color_Method)(ent->color.rgb >> 24);
        }
      else if (version < R_2007 && eed_is (data, "RTMaterial")
               && (v = upc_eed_next (ent, i, 5)) && v->u.eed_5.entity)
        {
          ent->material_flags = 3;
          ent->material = upc_handleref (dwg, v->u.eed_5.entity);
        }
      else if (version < R_2010 && eed_is (data, "RTVisualStyle")
               && (v = upc_eed_next (ent, i, 5)) && v->u.eed_5.entity)
        {
          ent->has_full_visualstyle = 1;
          ent->full_visualstyle = upc_handleref (dwg, v->u.eed_5.entity);
        }
    }
}

/* The ACDB_RECOMPOSE_DATA XRECORD: 90 1, then a 330 for each object
   AutoCAD restores from its round-trip data. */
static const Dwg_Resbuf *
upc_recompose (Dwg_Data *restrict dwg)
{
  Dwg_Object *obj = upc_nod_item (dwg, "ACDB_RECOMPOSE_DATA");
  if (!obj || obj->fixedtype != DWG_TYPE_XRECORD || !obj->tio.object
      || !obj->tio.object->tio.XRECORD)
    return NULL;
  return obj->tio.object->tio.XRECORD->xdata;
}

static bool
upc_is_listed (const Dwg_Resbuf *restrict rb, const BITCODE_RLL handle)
{
  for (; rb; rb = rb->nextrb)
    if (rb->type == 330 && rb->value.absref == handle)
      return true;
  return false;
}

void
dwg_upconvert (Dwg_Data *restrict dwg)
{
  const Dwg_Version_Type version = dwg->header.version;
  BITCODE_RLL apps[ARRAY_SIZE (dimstyle_rt)];
  BITCODE_RLL acad, annotative;
  const Dwg_Resbuf *recompose;
  if (version < R_13b1 || version >= R_2018)
    return;
  loglevel = dwg->opts & DWG_OPTS_LOGLEVEL;
  recompose = upc_recompose (dwg);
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
      if (obj->supertype == DWG_SUPERTYPE_ENTITY && acad && version < R_2010)
        upconvert_entity (dwg, obj->tio.entity, acad);
      switch (obj->fixedtype)
        {
        case DWG_TYPE_DIMSTYLE:
          if (version < R_2007 && obj->tio.object->tio.DIMSTYLE)
            upconvert_DIMSTYLE (dwg, obj, apps);
          break;
        case DWG_TYPE_MTEXT:
          if (acad && obj->tio.entity->tio.MTEXT
              && upc_is_listed (recompose, obj->handle.value))
            upconvert_MTEXT (obj, acad, annotative);
          break;
        case DWG_TYPE_LAYOUT:
        case DWG_TYPE_PLOTSETTINGS:
          if (version < R_2004 && obj->tio.object->tio.LAYOUT)
            upconvert_shadeplot (dwg, obj);
          break;
        case DWG_TYPE_VIEWPORT:
          if (version < R_2007 && obj->tio.entity->tio.VIEWPORT)
            upconvert_shadeplot (dwg, obj);
          break;
        default:
          break;
        }
    }
  // after the DIMSTYLEs, for the current one
  if (version < R_2007)
    upconvert_header_vars_r2007 (dwg);
}

/* Writing: the round-trip data of the fields an older release has not. */

static Dwg_Eed_Data *
rt_item (const BITCODE_RC code, const size_t size)
{
  Dwg_Eed_Data *data = (Dwg_Eed_Data *)calloc (
      1, size < sizeof (Dwg_Eed_Data) ? sizeof (Dwg_Eed_Data) : size);
  if (data)
    data->code = code;
  return data;
}

static Dwg_Eed_Data *
rt_70 (const int value)
{
  Dwg_Eed_Data *data = rt_item (70, 0);
  if (data)
    data->u.eed_70.rs = (BITCODE_RS)value;
  return data;
}

static Dwg_Eed_Data *
rt_71 (const BITCODE_RL value)
{
  Dwg_Eed_Data *data = rt_item (71, 0);
  if (data)
    data->u.eed_71.rl = value;
  return data;
}

static Dwg_Eed_Data *
rt_40 (const double value)
{
  Dwg_Eed_Data *data = rt_item (40, 0);
  if (data)
    data->u.eed_40.real = value;
  return data;
}

static Dwg_Eed_Data *
rt_5 (const BITCODE_RLL ref)
{
  Dwg_Eed_Data *data = rt_item (5, 0);
  if (data)
    data->u.eed_5.entity = ref;
  return data;
}

static Dwg_Eed_Data *
rt_4 (const unsigned char *restrict bytes, const BITCODE_RC len)
{
  Dwg_Eed_Data *data
      = rt_item (4, offsetof (Dwg_Eed_Data, u.eed_4.data) + len);
  if (data)
    {
      data->u.eed_4.length = len;
      memcpy (data->u.eed_4.data, bytes, len);
    }
  return data;
}

static Dwg_Eed_Data *
rt_0 (const char *restrict str, const BITCODE_RS codepage)
{
  const size_t len = strlen (str);
  Dwg_Eed_Data *data
      = rt_item (0, offsetof (Dwg_Eed_Data, u.eed_0.string) + len + 1);
  if (data)
    {
      data->u.eed_0.length = (BITCODE_RS)len;
      data->u.eed_0.codepage = codepage;
      memcpy (data->u.eed_0.string, str, len + 1);
    }
  return data;
}

/* An AcCmColor as binary data, see upc_color */
static void
rt_color_bytes (unsigned char *restrict bytes, const Dwg_Color *restrict color)
{
  BITCODE_BL rgb = color->rgb;
  if (!(rgb >> 24))
    rgb = color->index == 256 ? 0xc0000000
          : color->index == 0 ? 0xc1000000
                              : 0xc3000000 | (color->index & 0xff);
  memset (bytes, 0, 24);
  bytes[0] = 24;
  bytes[4] = 1;
  for (int i = 0; i < 4; i++)
    bytes[8 + i] = (rgb >> (8 * i)) & 0xff;
}

/* Append the items to the EED of the app, or as a new EED of the app. */
static void
rt_eed_append (Dwg_Data *restrict dwg, Dwg_Eed **restrict eedp,
               BITCODE_BL *restrict num_eedp, const BITCODE_RLL app,
               Dwg_Eed_Data **restrict items, const BITCODE_BL n)
{
  BITCODE_BL num = *num_eedp, start = num, at = num;
  Dwg_Eed *eed;
  for (BITCODE_BL i = 0; i < num; i++)
    if ((*eedp)[i].size && (*eedp)[i].handle.value == app)
      {
        start = i;
        for (at = i + 1; at < num && !(*eedp)[at].size; at++)
          ;
      }
  eed = (Dwg_Eed *)realloc (*eedp, (num + n + 1) * sizeof (Dwg_Eed));
  if (!eed)
    {
      for (BITCODE_BL i = 0; i < n; i++)
        free (items[i]);
      return;
    }
  memmove (&eed[at + n], &eed[at], (num - at) * sizeof (Dwg_Eed));
  memset (&eed[at], 0, n * sizeof (Dwg_Eed));
  memset (&eed[num + n], 0, sizeof (Dwg_Eed));
  for (BITCODE_BL i = 0; i < n; i++)
    eed[at + i].data = items[i];
  if (start == num)
    dwg_add_handle (&eed[at].handle, 5, app, NULL);
  else
    {
      // the size and data are written from the items
      free (eed[start].raw);
      eed[start].raw = NULL;
    }
  eed[start].size = 1;
  *eedp = eed;
  *num_eedp = num + n;
  (void)dwg;
}

static BITCODE_RLL
rt_appid (Dwg_Data *restrict dwg, const char *restrict name)
{
  BITCODE_RLL app = upc_appid (dwg, name);
  if (!app)
    {
      Dwg_Object_APPID *appid = dwg_add_APPID (dwg, name);
      app = appid ? dwg_obj_generic_handlevalue (appid) : 0;
    }
  return app;
}

static bool
rt_is_default (Dwg_Data *restrict dwg, const Upc_Field *restrict f,
               const void *restrict base)
{
  const char *p = (const char *)base + f->offset;
  switch (f->kind)
    {
    case UPC_BD:
      return *(const BITCODE_BD *)p == f->def;
    case UPC_BS:
      return *(const BITCODE_BS *)p == (BITCODE_BS)f->def;
    case UPC_H:
      {
        const BITCODE_H ref = *(const BITCODE_H *)p;
        BITCODE_H vs;
        if (!ref || !ref->absolute_ref)
          return true;
        if (!f->vs)
          return false;
        vs = upc_visualstyle (dwg, f->vs);
        return vs && vs->absolute_ref == ref->absolute_ref;
      }
    case UPC_CMC:
      {
        const Dwg_Color *color = (const Dwg_Color *)p;
        // the method, if any, has the color
        switch (color->rgb >> 24)
          {
          case 0:
            return color->index == (BITCODE_BS)f->def;
          case 0xc1:
            return f->def == 0;
          case 0xc3:
            return (color->rgb & 0xff) == (BITCODE_BL)f->def;
          default:
            return false;
          }
      }
    default:
      return true;
    }
}

static Dwg_Eed_Data *
rt_value (const Upc_Field *restrict f, const void *restrict base)
{
  const char *p = (const char *)base + f->offset;
  unsigned char bytes[24];
  switch (f->kind)
    {
    case UPC_BD:
      return rt_40 (*(const BITCODE_BD *)p);
    case UPC_BS:
      return rt_70 (*(const BITCODE_BS *)p);
    case UPC_H:
      return rt_5 (
          *(const BITCODE_H *)p ? (*(const BITCODE_H *)p)->absolute_ref : 0);
    case UPC_CMC:
      rt_color_bytes (bytes, (const Dwg_Color *)p);
      return rt_4 (bytes, sizeof (bytes));
    default:
      return NULL;
    }
}

static Dwg_Object *
rt_nod (Dwg_Data *restrict dwg)
{
  BITCODE_H nod = dwg->header_vars.DICTIONARY_NAMED_OBJECT;
  return nod && nod->absolute_ref
             ? dwg_resolve_handle (dwg, nod->absolute_ref)
             : dwg_get_first_object (dwg, DWG_TYPE_DICTIONARY);
}

static void
rt_owner (Dwg_Data *restrict dwg, Dwg_Object *restrict obj,
          const BITCODE_RLL owner, const bool reactor)
{
  Dwg_Object_Object *oo = obj->tio.object;
  oo->ownerhandle = dwg_add_handleref (dwg, 4, owner, NULL);
  if (reactor && !oo->num_reactors)
    {
      oo->reactors = (BITCODE_H *)calloc (1, sizeof (BITCODE_H));
      if (oo->reactors)
        {
          oo->reactors[0] = dwg_add_handleref (dwg, 4, owner, NULL);
          oo->num_reactors = 1;
        }
    }
}

/* A new XRECORD in the DICTIONARY, owned by it. */
static Dwg_Object_XRECORD *
rt_xrecord (Dwg_Data *restrict dwg, Dwg_Object_DICTIONARY *restrict dict,
            const char *restrict key)
{
  int error;
  Dwg_Object *dictobj = dwg_obj_generic_to_object (dict, &error);
  BITCODE_RLL owner = dictobj ? dictobj->handle.value : 0;
  Dwg_Object_XRECORD *xrec = dwg_add_XRECORD (dict, key);
  Dwg_Object *obj = xrec ? dwg_obj_generic_to_object (xrec, &error) : NULL;
  if (!obj)
    return NULL;
  rt_owner (dwg, obj, owner, true);
  xrec->cloning = 1;
  return xrec;
}

/* The size of the data as written before R2007. */
static void
rt_xdata_size (Dwg_Object_XRECORD *restrict xrec)
{
  BITCODE_BL size = 0;
  for (const Dwg_Resbuf *rb = xrec->xdata; rb; rb = rb->nextrb)
    switch (dwg_resbuf_value_type (rb->type))
      {
      case DWG_VT_STRING:
        size += 5 + rb->value.str.size;
        break;
      case DWG_VT_BINARY:
        size += 3 + rb->value.str.size;
        break;
      case DWG_VT_BOOL:
      case DWG_VT_INT8:
        size += 3;
        break;
      case DWG_VT_INT16:
        size += 4;
        break;
      case DWG_VT_INT32:
        size += 6;
        break;
      case DWG_VT_POINT3D:
        size += 26;
        break;
      default: // 8 bytes
        size += 10;
        break;
      }
  xrec->xdata_size = size;
}

static void
rt_xrecord_section (Dwg_Object_XRECORD *restrict xrec,
                    const char *restrict name)
{
  dwg_add_XRECORD_string (xrec, 102, (BITCODE_BS)strlen (name), name);
}

/* The ACAD_2007HEADERVARS_RT dictionary of the variables that are not
   AutoCAD's defaults. */
static void
downconvert_header_vars (Dwg_Data *restrict dwg)
{
  Dwg_Object *nod = rt_nod (dwg);
  Dwg_Object_DICTIONARY *dict = NULL;
  BITCODE_RLL nodref;
  if (!nod || nod->fixedtype != DWG_TYPE_DICTIONARY
      || upc_nod_item (dwg, "ACAD_2007HEADERVARS_RT"))
    return;
  nodref = nod->handle.value;
  for (int j = 0; j < ARRAY_SIZE (header_rt); j++)
    {
      const Upc_Field *f = &header_rt[j];
      Dwg_Header_Variables *hv = &dwg->header_vars;
      const char *p = (const char *)hv + f->offset;
      Dwg_Object_XRECORD *xrec;
      if (rt_is_default (dwg, f, hv))
        continue;
      if (!dict)
        {
          int error;
          Dwg_Object *obj;
          dict = dwg_add_DICTIONARY (dwg, NULL, NULL, 0);
          obj = dict ? dwg_obj_generic_to_object (dict, &error) : NULL;
          nod = dwg_resolve_handle (dwg, nodref);
          if (!obj || !nod)
            return;
          rt_owner (dwg, obj, nodref, true);
          dict->cloning = 1;
          dwg_add_DICTIONARY_item (nod->tio.object->tio.DICTIONARY,
                                   "ACAD_2007HEADERVARS_RT",
                                   obj->handle.value);
        }
      xrec = rt_xrecord (dwg, dict, f->name);
      if (!xrec)
        return;
      switch (f->kind)
        {
        case UPC_BD:
          dwg_add_XRECORD_real (xrec, f->code, *(const BITCODE_BD *)p);
          break;
        case UPC_BS:
          dwg_add_XRECORD_int16 (xrec, f->code, *(const BITCODE_BS *)p);
          break;
        case UPC_H:
          {
            Dwg_Handle h = { 0 };
            h.value = (*(const BITCODE_H *)p)->absolute_ref;
            dwg_add_XRECORD_handle (xrec, f->code, h);
          }
          break;
        case UPC_CMC:
          {
            unsigned char bytes[24];
            rt_color_bytes (bytes, (const Dwg_Color *)p);
            dwg_add_XRECORD_binary (xrec, f->code, sizeof (bytes), bytes);
          }
          break;
        default:
          break;
        }
      rt_xdata_size (xrec);
      LOG_TRACE ("downconvert %s to ACAD_2007HEADERVARS_RT\n", f->name);
    }
}

/* The ACAD_DSTYLE_* EED of the fields that are not AutoCAD's defaults. */
static void
downconvert_DIMSTYLE_rt (Dwg_Data *restrict dwg, const BITCODE_BL index)
{
  for (int j = 0; j < ARRAY_SIZE (dimstyle_rt);)
    {
      Dwg_Object *obj = &dwg->object[index];
      Dwg_Object_DIMSTYLE *_obj = obj->tio.object->tio.DIMSTYLE;
      Dwg_Eed_Data *items[4];
      BITCODE_BL n = 0;
      BITCODE_RLL app;
      bool need = false;
      int k;
      for (k = j; k < ARRAY_SIZE (dimstyle_rt)
                  && strEQ (dimstyle_rt[k].name, dimstyle_rt[j].name);
           k++)
        need |= !rt_is_default (dwg, &dimstyle_rt[k], _obj);
      if (!need)
        {
          j = k;
          continue;
        }
      // may add the APPID and move the objects
      app = rt_appid (dwg, dimstyle_rt[j].name);
      obj = &dwg->object[index];
      if (!app || dwg_has_eed_appid (obj->tio.object, app))
        {
          j = k;
          continue;
        }
      for (; j < k; j++)
        {
          items[n++] = rt_70 (dimstyle_rt[j].code);
          items[n++] = rt_value (&dimstyle_rt[j], _obj);
        }
      rt_eed_append (dwg, &obj->tio.object->eed, &obj->tio.object->num_eed,
                     app, items, n);
    }
}

/* The context data with the columns of an annotative MTEXT. */
static const Dwg_Object_MTEXTOBJECTCONTEXTDATA *
rt_mtext_context (Dwg_Data *restrict dwg, const BITCODE_H xdic)
{
  Dwg_Object *mgr, *scales;
  Dwg_Object_DICTIONARY *_obj;
  if (!xdic || !xdic->absolute_ref)
    return NULL;
  mgr = upc_dict_item (dwg, xdic->absolute_ref, "AcDbContextDataManager");
  scales
      = mgr ? upc_dict_item (dwg, mgr->handle.value, "ACDB_ANNOTATIONSCALES")
            : NULL;
  if (!scales || scales->fixedtype != DWG_TYPE_DICTIONARY
      || !(_obj = scales->tio.object->tio.DICTIONARY) || !_obj->itemhandles)
    return NULL;
  for (BITCODE_BL i = 0; i < _obj->numitems; i++)
    {
      Dwg_Object *o
          = _obj->itemhandles[i]
                ? dwg_resolve_handle (dwg, _obj->itemhandles[i]->absolute_ref)
                : NULL;
      if (o && o->fixedtype == DWG_TYPE_MTEXTOBJECTCONTEXTDATA
          && o->tio.object->tio.MTEXTOBJECTCONTEXTDATA
          && o->tio.object->tio.MTEXTOBJECTCONTEXTDATA->is_default)
        return o->tio.object->tio.MTEXTOBJECTCONTEXTDATA;
    }
  return NULL;
}

/* The MTEXT columns as ACAD EED, see upconvert_MTEXT. */
static bool
downconvert_MTEXT_rt (Dwg_Data *restrict dwg, const BITCODE_BL index,
                      const BITCODE_RLL acad)
{
  Dwg_Object *obj = &dwg->object[index];
  Dwg_Object_Entity *ent = obj->tio.entity;
  Dwg_Entity_MTEXT *_obj = ent->tio.MTEXT;
  const Dwg_Object_MTEXTOBJECTCONTEXTDATA *cd = NULL;
  BITCODE_BL type, count, num_heights, n = 0;
  BITCODE_BD width, gutter, *heights;
  BITCODE_B auto_height, flow_reversed;
  const BITCODE_RS cp = dwg->header.codepage;
  Dwg_Eed_Data **items;
  if (_obj->is_not_annotative)
    {
      type = _obj->column_type;
      count = type == 1 ? _obj->numfragments : _obj->num_column_heights;
      num_heights = _obj->num_column_heights;
      heights = _obj->column_heights;
      width = _obj->column_width;
      gutter = _obj->gutter;
      auto_height = _obj->auto_height;
      flow_reversed = _obj->flow_reversed;
    }
  else if ((cd = rt_mtext_context (dwg, ent->xdicobjhandle)))
    {
      type = cd->column_type;
      count = cd->num_column_heights;
      num_heights = type == 2 ? cd->num_column_heights : 0;
      heights = cd->column_heights;
      width = cd->column_width;
      gutter = cd->gutter;
      auto_height = cd->auto_height;
      flow_reversed = cd->flow_reversed;
    }
  else
    return false;
  if (!type || !heights)
    num_heights = 0;
  if (!type)
    return false;
  for (BITCODE_BL i = 0; i < ent->num_eed; i++)
    if (ent->eed[i].data
        && eed_is (ent->eed[i].data, "ACAD_MTEXT_COLUMN_INFO_BEGIN"))
      return false;
  items = (Dwg_Eed_Data **)calloc (17 + num_heights, sizeof (Dwg_Eed_Data *));
  if (!items)
    return false;
  items[n++] = rt_0 ("ACAD_MTEXT_COLUMN_INFO_BEGIN", cp);
  items[n++] = rt_70 (75);
  items[n++] = rt_70 ((int)type);
  items[n++] = rt_70 (79);
  items[n++] = rt_70 (auto_height);
  items[n++] = rt_70 (76);
  items[n++] = rt_70 ((int)count);
  items[n++] = rt_70 (78);
  items[n++] = rt_70 (flow_reversed);
  items[n++] = rt_70 (48);
  items[n++] = rt_40 (width);
  items[n++] = rt_70 (49);
  items[n++] = rt_40 (gutter);
  items[n++] = rt_70 (50);
  items[n++] = rt_70 ((int)num_heights);
  // a negative height is the extents height, AutoCAD writes 0
  for (BITCODE_BL i = 0; i < num_heights; i++)
    items[n++] = rt_40 (heights[i] < 0.0 ? 0.0 : heights[i]);
  items[n++] = rt_0 ("ACAD_MTEXT_COLUMN_INFO_END", cp);
  rt_eed_append (dwg, &ent->eed, &ent->num_eed, acad, items, n);
  free (items);
  LOG_TRACE ("downconvert MTEXT " FORMAT_HV " columns to EED\n",
             obj->handle.value);
  return true;
}

static bool
rt_has_string (const Dwg_Object_Entity *restrict ent, const BITCODE_RLL app,
               const char *restrict str)
{
  BITCODE_RLL a = 0;
  for (BITCODE_BL i = 0; i < ent->num_eed; i++)
    {
      if (ent->eed[i].size)
        a = ent->eed[i].handle.value;
      if (a == app && eed_is (ent->eed[i].data, str))
        return true;
    }
  return false;
}

/* The entity fields as ACAD EED, see upconvert_entity. AutoCAD's DXF has
   none. */
static void
downconvert_entity_rt (Dwg_Data *restrict dwg, Dwg_Object_Entity *restrict ent,
                       const BITCODE_RLL acad)
{
  const Dwg_Version_Type version = dwg->header.version;
  const Dwg_Version_Type from = dwg->header.from_version;
  const BITCODE_RS cp = dwg->header.codepage;
  Dwg_Eed_Data *items[8];
  BITCODE_BL n = 0;
  if (version < R_2004 && from >= R_2004 && (ent->color.flag & 0xc0) == 0x80
      && !rt_has_string (ent, acad, "RTTcAl"))
    {
      items[n++] = rt_0 ("RTTcAl", cp);
      items[n++] = rt_70 ((ent->color.index & 0x1ff) | (ent->color.flag << 8));
      items[n++] = rt_71 (ent->color.rgb);
      items[n++] = rt_0 ("$$NoName$$", cp);
    }
  if (version < R_2007 && from >= R_2007 && ent->material_flags == 3
      && ent->material && ent->material->absolute_ref
      && !rt_has_string (ent, acad, "RTMaterial"))
    {
      items[n++] = rt_0 ("RTMaterial", cp);
      items[n++] = rt_5 (ent->material->absolute_ref);
    }
  if (version < R_2010 && from >= R_2010 && ent->has_full_visualstyle
      && ent->full_visualstyle && ent->full_visualstyle->absolute_ref
      && !rt_has_string (ent, acad, "RTVisualStyle"))
    {
      items[n++] = rt_0 ("RTVisualStyle", cp);
      items[n++] = rt_5 (ent->full_visualstyle->absolute_ref);
    }
  if (n)
    rt_eed_append (dwg, &ent->eed, &ent->num_eed, acad, items, n);
}

/* A new ACAD_XREC_ROUNDTRIP XRECORD in the extension dictionary, which is
   added when missing. NULL when the object has one. */
static Dwg_Object_XRECORD *
rt_roundtrip_xrecord (Dwg_Data *restrict dwg, const BITCODE_BL index)
{
  Dwg_Object *obj = &dwg->object[index];
  const bool is_ent = obj->supertype == DWG_SUPERTYPE_ENTITY;
  const BITCODE_RLL owner = obj->handle.value;
  BITCODE_H xdic = is_ent ? obj->tio.entity->xdicobjhandle
                          : obj->tio.object->xdicobjhandle;
  Dwg_Object *xobj = xdic && xdic->absolute_ref
                         ? dwg_resolve_handle (dwg, xdic->absolute_ref)
                         : NULL;
  Dwg_Object_DICTIONARY *dict;
  if (xobj && xobj->fixedtype == DWG_TYPE_DICTIONARY)
    {
      if (upc_dict_item (dwg, xobj->handle.value, "ACAD_XREC_ROUNDTRIP"))
        return NULL;
      dict = xobj->tio.object->tio.DICTIONARY;
    }
  else
    {
      int error;
      BITCODE_H ref;
      dict = dwg_add_DICTIONARY (dwg, NULL, NULL, 0);
      xobj = dict ? dwg_obj_generic_to_object (dict, &error) : NULL;
      if (!xobj)
        return NULL;
      rt_owner (dwg, xobj, owner, false);
      dict->is_hardowner = 1;
      dict->cloning = 1;
      ref = dwg_add_handleref (dwg, 3, xobj->handle.value, NULL);
      obj = &dwg->object[index];
      if (is_ent)
        {
          obj->tio.entity->xdicobjhandle = ref;
          obj->tio.entity->is_xdic_missing = 0;
        }
      else
        {
          obj->tio.object->xdicobjhandle = ref;
          obj->tio.object->is_xdic_missing = 0;
        }
    }
  return rt_xrecord (dwg, dict, "ACAD_XREC_ROUNDTRIP");
}

static void
downconvert_shadeplot (Dwg_Data *restrict dwg, const BITCODE_BL index)
{
  Dwg_Object *obj = &dwg->object[index];
  Dwg_Object_PLOTSETTINGS *_obj
      = obj->fixedtype == DWG_TYPE_LAYOUT
            ? &obj->tio.object->tio.LAYOUT->plotsettings
            : obj->tio.object->tio.PLOTSETTINGS;
  Dwg_Object_XRECORD *xrec = rt_roundtrip_xrecord (dwg, index);
  if (!xrec)
    return;
  rt_xrecord_section (xrec, "SHADEPLOT");
  dwg_add_XRECORD_int16 (xrec, 70, _obj->shadeplot_type);
  rt_xrecord_section (xrec, "SHADEPLOTRESLEVEL");
  dwg_add_XRECORD_int16 (xrec, 70, _obj->shadeplot_reslevel);
  rt_xrecord_section (xrec, "SHADEPLOTCUSTOMDPI");
  dwg_add_XRECORD_int16 (xrec, 70, _obj->shadeplot_customdpi);
  rt_xdata_size (xrec);
}

static void
downconvert_VIEWPORT_rt (Dwg_Data *restrict dwg, const BITCODE_BL index,
                         const bool dxf)
{
  const Dwg_Version_Type version = dwg->header.version;
  const Dwg_Object_Entity *ent = dwg->object[index].tio.entity;
  Dwg_Entity_VIEWPORT *_obj = ent->tio.VIEWPORT;
  Dwg_Object_XRECORD *xrec = rt_roundtrip_xrecord (dwg, index);
  if (!xrec)
    return;
  if (version < R_2004)
    {
      rt_xrecord_section (xrec, "SHADEPLOT");
      dwg_add_XRECORD_int16 (xrec, 70, _obj->shadeplot_mode);
    }
  // AutoCAD's DXF has no more
  if (dwg->header.from_version >= R_2007 && !dxf)
    {
      // else in the EED, see downconvert_entity_rt
      if (_obj->visualstyle && _obj->visualstyle->absolute_ref
          && !(ent->has_full_visualstyle && ent->full_visualstyle
               && ent->full_visualstyle->absolute_ref))
        {
          Dwg_Handle h = { 0 };
          h.value = _obj->visualstyle->absolute_ref;
          rt_xrecord_section (xrec, "VISUALSTYLE");
          dwg_add_XRECORD_handle (xrec, 340, h);
        }
      rt_xrecord_section (xrec, "GRIDDISPLAY");
      dwg_add_XRECORD_int16 (xrec, 70, (_obj->status_flag >> 18) & 0xf);
      rt_xrecord_section (xrec, "GRIDMAJOR");
      dwg_add_XRECORD_int16 (xrec, 70, _obj->grid_major);
      rt_xrecord_section (xrec, "DEFAULTLIGHTING");
      dwg_add_XRECORD_int8 (xrec, 280, _obj->use_default_lights);
      rt_xrecord_section (xrec, "DEFAULTLIGHTINGTYPE");
      dwg_add_XRECORD_int16 (xrec, 70, _obj->default_lighting_type);
      rt_xrecord_section (xrec, "BRIGHTNESS");
      dwg_add_XRECORD_real (xrec, 141, _obj->brightness);
      rt_xrecord_section (xrec, "CONTRAST");
      dwg_add_XRECORD_real (xrec, 142, _obj->contrast);
    }
  rt_xdata_size (xrec);
}

/* The objects to restore from their round-trip data, see upc_recompose. */
static void
downconvert_recompose (Dwg_Data *restrict dwg,
                       const BITCODE_RLL *restrict handles, const BITCODE_BL n)
{
  Dwg_Object *obj = upc_nod_item (dwg, "ACDB_RECOMPOSE_DATA");
  Dwg_Object_XRECORD *xrec;
  if (!n)
    return;
  if (obj)
    {
      if (obj->fixedtype != DWG_TYPE_XRECORD || !obj->tio.object)
        return;
      xrec = obj->tio.object->tio.XRECORD;
    }
  else
    {
      Dwg_Object *nod = rt_nod (dwg);
      if (!nod || nod->fixedtype != DWG_TYPE_DICTIONARY)
        return;
      xrec = rt_xrecord (dwg, nod->tio.object->tio.DICTIONARY,
                         "ACDB_RECOMPOSE_DATA");
      if (!xrec)
        return;
      dwg_add_XRECORD_int32 (xrec, 90, 1);
    }
  for (BITCODE_BL i = 0; i < n; i++)
    {
      Dwg_Handle h = { 0 };
      h.value = handles[i];
      dwg_add_XRECORD_handle (xrec, 330, h);
    }
  rt_xdata_size (xrec);
}

/* Before writing an older release: the round-trip data AutoCAD writes for
   the fields the release has not, which dwg_upconvert reads. */
void
dwg_downconvert_roundtrip (Dwg_Data *restrict dwg, const bool dxf)
{
  const Dwg_Version_Type version = dwg->header.version;
  const Dwg_Version_Type from = dwg->header.from_version;
  const BITCODE_BL num_objects = dwg->num_objects;
  BITCODE_RLL acad = 0;
  BITCODE_RLL *recompose = NULL;
  BITCODE_BL num_recompose = 0;
  if (version < R_2000b || version >= R_2018 || from <= version)
    return;
  loglevel = dwg->opts & DWG_OPTS_LOGLEVEL;
  if (version < R_2007 && from >= R_2007)
    downconvert_header_vars (dwg);
  if (from >= R_2018 || (from >= R_2004 && !dxf))
    acad = rt_appid (dwg, "ACAD");
  // not the objects added here
  for (BITCODE_BL i = 0; i < num_objects; i++)
    {
      Dwg_Object *obj = &dwg->object[i];
      if (obj->supertype == DWG_SUPERTYPE_ENTITY ? !obj->tio.entity
                                                 : !obj->tio.object)
        continue;
      if (obj->supertype == DWG_SUPERTYPE_ENTITY && acad && !dxf
          && version < R_2010)
        downconvert_entity_rt (dwg, obj->tio.entity, acad);
      switch (obj->fixedtype)
        {
        case DWG_TYPE_DIMSTYLE:
          if (version < R_2007 && from >= R_2007
              && obj->tio.object->tio.DIMSTYLE)
            downconvert_DIMSTYLE_rt (dwg, i);
          break;
        case DWG_TYPE_MTEXT:
          if (from >= R_2018 && acad && obj->tio.entity->tio.MTEXT
              && downconvert_MTEXT_rt (dwg, i, acad))
            {
              BITCODE_RLL *r = (BITCODE_RLL *)realloc (
                  recompose, (num_recompose + 1) * sizeof (BITCODE_RLL));
              if (r)
                {
                  recompose = r;
                  recompose[num_recompose++] = dwg->object[i].handle.value;
                }
            }
          break;
        case DWG_TYPE_LAYOUT:
        case DWG_TYPE_PLOTSETTINGS:
          if (version < R_2004 && from >= R_2004
              && obj->tio.object->tio.LAYOUT)
            downconvert_shadeplot (dwg, i);
          break;
        case DWG_TYPE_VIEWPORT:
          if ((version < R_2004 ? from >= R_2004 : from >= R_2007 && !dxf)
              && version < R_2007 && obj->tio.entity->tio.VIEWPORT)
            downconvert_VIEWPORT_rt (dwg, i, dxf);
          break;
        default:
          break;
        }
    }
  downconvert_recompose (dwg, recompose, num_recompose);
  free (recompose);
}
