/*
 * nautilus-group-directory.h: a sidebar group as a folder
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include "nautilus-directory.h"

G_BEGIN_DECLS

#define NAUTILUS_GROUP_DIRECTORY_PROVIDER_NAME "group-directory-provider"
#define SCHEME_GROUP "mako-group"

#define NAUTILUS_TYPE_GROUP_DIRECTORY (nautilus_group_directory_get_type ())

G_DECLARE_FINAL_TYPE (NautilusGroupDirectory, nautilus_group_directory, NAUTILUS, GROUP_DIRECTORY, NautilusDirectory);

/* What the sidebar shows in group @id ("bookmarks", "recent", ...):
 * its title and icon, and the URIs of its rows (char *). Every folder of
 * that group updates. */
void        nautilus_group_directory_publish (const char *id,
                                              const char *title,
                                              const char *icon,
                                              GPtrArray  *uris);

/* mako-group://ID/ */
GFile      *nautilus_group_directory_location_for (const char *id);
gboolean    nautilus_group_directory_is_location  (GFile      *location);
/* For mako-group://ID/: the group's title and icon name, or NULL. */
const char *nautilus_group_directory_title_for    (GFile      *location);
const char *nautilus_group_directory_icon_for     (GFile      *location);

G_END_DECLS
