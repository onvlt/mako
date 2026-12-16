/*
 * nautilus-gdrive.h: Google Drive, a local folder synced both ways
 *
 * The syncing is done by the mako-gdrive helper (rclone bisync, run as a
 * systemd user service); Mako reads its status file and offers the
 * place, the menu and the online-only folders.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <adwaita.h>
#include <gtk/gtk.h>

#include "nautilus-types.h"

G_BEGIN_DECLS

#define NAUTILUS_TYPE_GDRIVE (nautilus_gdrive_get_type ())
G_DECLARE_FINAL_TYPE (NautilusGdrive, nautilus_gdrive, NAUTILUS, GDRIVE, GObject)

/* The one hub. Its "changed" signal tells about a new state, new
 * online-only folders and the setting being turned on or off. Getting it
 * the first time adds the app.gdrive-* actions to the application. */
NautilusGdrive *nautilus_gdrive_get              (void);

/* Whether Google Drive is on in Preferences > Features. */
gboolean     nautilus_gdrive_enabled             (void);
/* The local folder, e.g. ~/Google Drive. */
GFile       *nautilus_gdrive_get_folder          (void);
gboolean     nautilus_gdrive_is_root             (GFile          *location);
/* Inside the folder (not the folder itself). */
gboolean     nautilus_gdrive_contains            (GFile          *location);
/* A placeholder for a Drive folder that isn't on this computer. */
gboolean     nautilus_gdrive_is_online_only      (GFile          *location);
/* A folder being brought down after "Keep on This Computer". */
gboolean     nautilus_gdrive_is_downloading      (GFile          *location);

/* The sidebar's icon and tooltip for the state (syncing, offline…). */
GIcon       *nautilus_gdrive_get_state_icon      (void);
char        *nautilus_gdrive_get_state_tooltip   (void);

/* The Google Drive submenu for @selection (NautilusFile); FALSE when it
 * has nothing to offer. */
gboolean     nautilus_gdrive_fill_menu           (GMenu          *section,
                                                  GList          *selection);
/* The extra section of the sidebar row's menu. */
GMenuModel  *nautilus_gdrive_place_menu          (void);

/* Fills the empty-folder page for an online-only folder or for the
 * Drive folder before it is connected; FALSE for any other folder. */
gboolean     nautilus_gdrive_fill_status_page    (AdwStatusPage  *page,
                                                  GFile          *location);

G_END_DECLS
