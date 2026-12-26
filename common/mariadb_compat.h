/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov <leontodys@gmail.com>

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA
*/

/* What MariaDB 11.4 and 11.8 declare in another way than later versions */

#pragma once

#include <my_global.h>
#include <type_traits>
#include "sql_class.h"
#include "datadict.h"

namespace myduck
{

template <typename EnumField> inline const TYPELIB *labels_of(EnumField *field)
{
#if MYSQL_VERSION_ID >= 110500
  return field->typelib();
#else
  return field->typelib;
#endif
}

template <typename ItemType>
inline bool walk_with_subqueries(ItemType *item, Item_processor processor,
                                 void *arg)
{
  if constexpr (std::is_invocable_v<decltype(&ItemType::walk), ItemType *,
                                    Item_processor, void *, unsigned>)
    return item->walk(processor, arg, 1);
  else
    return item->walk(processor, true, arg);
}

template <typename FrmType>
inline Table_type frm_type_compat(FrmType frm_type, char *path,
                                  LEX_CSTRING *engine)
{
  if constexpr (std::is_invocable_v<FrmType, THD *, char *, LEX_CSTRING *,
                                    LEX_CUSTRING *>)
    return frm_type(nullptr, path, engine, nullptr);
  else
    return frm_type(nullptr, path, engine, nullptr, nullptr);
}

} // namespace myduck
