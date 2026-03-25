#include "ns_ss_manager.h"
#include "../common/net_utils.h"
#include "ns_globals.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <poll.h>
#include <limits.h>

#define NS_MAX_SS_NODES 2048

// Helper: Find SS by ID in circular list
StorageServer* get_ss_by_id(int id) {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!g_ss_list_head) return NULL;
    
    StorageServer* curr = g_ss_list_head;
    do {
        if (curr->ss_id == id) return curr;
        curr = curr->next;
    } while (curr != g_ss_list_head);
    
    return NULL;
}

// Helper: Find SS by IP in circular list
static StorageServer* get_ss_by_ip(const char* ip, int client_port) {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!g_ss_list_head) return NULL;
    
    StorageServer* curr = g_ss_list_head;
    do {
        if (strcmp(curr->ip, ip) == 0 && curr->client_port == client_port) {
            return curr;
        }
        curr = curr->next;
    } while (curr != g_ss_list_head);
    
    return NULL;
}

// Helper: Get previous SS in circular list
static StorageServer* get_prev_ss(StorageServer* ss) {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!g_ss_list_head || !ss) return NULL;
    if (g_ss_count == 1) return ss;

    StorageServer* curr = g_ss_list_head;
    do {
        if (curr->next == ss) return curr;
        curr = curr->next;
    } while (curr != g_ss_list_head);

    return NULL;
}

// Helper: Return an online SS that currently stores backups for the given SS.
static StorageServer* get_ss_backing_up(StorageServer* ss) {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!ss || !g_ss_list_head) return NULL;

    StorageServer* curr = g_ss_list_head;
    do {
        if (curr != ss && curr->is_online) {
            for (int i = 0; i < curr->num_backup_servers; i++) {
                if (curr->backup_ss_ids[i] == ss->ss_id) {
                    return curr;
                }
            }
        }
        curr = curr->next;
    } while (curr != g_ss_list_head);

    return NULL;
}

// Distance-aware multi-backup planner.
// Graph model: complete graph on SS nodes, edge(i,j)=|dist_i-dist_j|+1.
// We run Dijkstra from each source SS and choose num_backup_servers targets.
// Selection policy: nearest first, then progressively farther nodes (spread) when possible.
static void recompute_backup_assignments_locked() {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!g_ss_list_head) return;

    StorageServer* nodes[NS_MAX_SS_NODES];
    int n = 0;

    StorageServer* curr = g_ss_list_head;
    do {
        if (n >= NS_MAX_SS_NODES) {
            fprintf(stderr, "NS: Too many storage servers (%d+). Skipping topology recompute to avoid truncation.\n",
                    NS_MAX_SS_NODES);
            return;
        }
        nodes[n++] = curr;
        curr = curr->next;
    } while (curr != g_ss_list_head);

    if (n == 0) return;

    if (n <= 1) {
        nodes[0]->backup_ss_id = -1;
        nodes[0]->num_backup_servers = 0;
        nodes[0]->pending_full_sync = false;
        printf("NS: Single SS - no backup assignment\n");
        return;
    }

    int requested = g_num_backup_servers;
    if (requested < 0) requested = 0;
    if (requested > MAX_BACKUP_SERVERS) requested = MAX_BACKUP_SERVERS;

    for (int i = 0; i < n; i++) {
        long dist[NS_MAX_SS_NODES];
        bool used[NS_MAX_SS_NODES];
        for (int k = 0; k < n; k++) {
            dist[k] = LONG_MAX / 4;
            used[k] = false;
        }
        dist[i] = 0;

        for (int iter = 0; iter < n; iter++) {
            int u = -1;
            long best = LONG_MAX / 4;
            for (int k = 0; k < n; k++) {
                if (!used[k] && dist[k] < best) {
                    best = dist[k];
                    u = k;
                }
            }
            if (u == -1) break;
            used[u] = true;

            for (int v = 0; v < n; v++) {
                if (v == u) continue;
                long weight = labs((long)nodes[u]->distance_to_ns - (long)nodes[v]->distance_to_ns) + 1;
                if (dist[u] + weight < dist[v]) {
                    dist[v] = dist[u] + weight;
                }
            }
        }

        int order[NS_MAX_SS_NODES];
        int m = 0;
        for (int k = 0; k < n; k++) {
            if (k != i) order[m++] = k;
        }

        for (int a = 0; a < m; a++) {
            for (int b = a + 1; b < m; b++) {
                if (dist[order[b]] < dist[order[a]]) {
                    int tmp = order[a];
                    order[a] = order[b];
                    order[b] = tmp;
                }
            }
        }

        int target_count = requested;
        if (target_count > m) target_count = m;

        int new_ids[MAX_BACKUP_SERVERS];
        int new_count = 0;
        bool taken[NS_MAX_SS_NODES];
        for (int t = 0; t < n; t++) taken[t] = false;

        const long spread_gap = 5;

        if (target_count > 0 && m > 0) {
            int nearest = order[0];
            new_ids[new_count++] = nodes[nearest]->ss_id;
            taken[nearest] = true;
            long last_dist = dist[nearest];

            for (int c = 1; c < m && new_count < target_count; c++) {
                int idx = order[c];
                if (taken[idx]) continue;
                if (dist[idx] >= last_dist + spread_gap) {
                    new_ids[new_count++] = nodes[idx]->ss_id;
                    taken[idx] = true;
                    last_dist = dist[idx];
                }
            }

            for (int c = 1; c < m && new_count < target_count; c++) {
                int idx = order[c];
                if (taken[idx]) continue;
                new_ids[new_count++] = nodes[idx]->ss_id;
                taken[idx] = true;
            }
        }

        bool changed = false;
        if (nodes[i]->num_backup_servers != new_count) changed = true;
        if (!changed) {
            for (int c = 0; c < new_count; c++) {
                if (nodes[i]->backup_ss_ids[c] != new_ids[c]) {
                    changed = true;
                    break;
                }
            }
        }

        nodes[i]->num_backup_servers = new_count;
        for (int c = 0; c < MAX_BACKUP_SERVERS; c++) {
            nodes[i]->backup_ss_ids[c] = (c < new_count) ? new_ids[c] : -1;
        }
        nodes[i]->backup_ss_id = (new_count > 0) ? new_ids[0] : -1;
        if (changed) {
            nodes[i]->pending_full_sync = true;
        }

        printf("NS: SS %d backup targets:", nodes[i]->ss_id);
        for (int c = 0; c < new_count; c++) {
            printf(" %d", new_ids[c]);
        }
        if (new_count == 0) printf(" none");
        printf("\n");
    }
}

static void notify_backup_assignments_locked(StorageServer* skip_ss) {
    // Note: Assumes g_ss_list_mutex is HELD
    if (!g_ss_list_head) return;

    StorageServer* curr = g_ss_list_head;
    do {
        StorageServer* next = curr->next;

        // Skip the specified SS (usually the one currently registering/recovering)
        if (curr == skip_ss) {
            curr = next;
            continue;
        }

        if (curr->is_online && !curr->is_syncing) {
            Req_UpdateBackup update;
            memset(&update, 0, sizeof(update));
            update.num_backup_servers = curr->num_backup_servers;
            update.backup_ss_id = (curr->num_backup_servers > 0) ? curr->backup_ss_ids[0] : -1;

            for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
                update.backup_ss_ids[i] = -1;
                update.backup_ports[i] = 0;
                strncpy(update.backup_ips[i], "", 16);
            }

            for (int i = 0; i < curr->num_backup_servers && i < MAX_BACKUP_SERVERS; i++) {
                int target_id = curr->backup_ss_ids[i];
                StorageServer* backup_ss = get_ss_by_id(target_id);
                update.backup_ss_ids[i] = target_id;
                if (backup_ss) {
                    strncpy(update.backup_ips[i], backup_ss->ip, 16);
                    update.backup_ports[i] = backup_ss->backup_port;
                }
            }

            if (update.backup_ss_id != -1) {
                StorageServer* first_backup = get_ss_by_id(update.backup_ss_id);
                if (first_backup) {
                    strncpy(update.backup_ip, first_backup->ip, 16);
                    update.backup_port = first_backup->backup_port;
                }
            } else {
                strncpy(update.backup_ip, "", 16);
                update.backup_port = 0;
            }

                 printf("NS: Notifying SS %d about backup topology change (%d targets)\n",
                     curr->ss_id, update.num_backup_servers);
                 if (send_response(curr->sock_fd, MSG_N2S_UPDATE_BACKUP, &update, sizeof(update)) < 0) {
                  fprintf(stderr, "NS: Failed to notify SS %d about backup topology change\n", curr->ss_id);
                 }
        }

        if (curr->pending_full_sync) {
            if (curr->num_backup_servers == 0) {
                curr->pending_full_sync = false;
            } else if (curr->is_online && !curr->is_syncing) {
                Req_ReReplicate re_repl;
                memset(&re_repl, 0, sizeof(re_repl));
                re_repl.num_backup_servers = 0;
                re_repl.backup_ss_id = -1;

                for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
                    re_repl.backup_ss_ids[i] = -1;
                    re_repl.backup_ports[i] = 0;
                    strncpy(re_repl.backup_ips[i], "", 16);
                }

                for (int i = 0; i < curr->num_backup_servers && i < MAX_BACKUP_SERVERS; i++) {
                    StorageServer* backup_ss = get_ss_by_id(curr->backup_ss_ids[i]);
                    if (backup_ss && backup_ss->is_online) {
                        int pos = re_repl.num_backup_servers++;
                        re_repl.backup_ss_ids[pos] = backup_ss->ss_id;
                        strncpy(re_repl.backup_ips[pos], backup_ss->ip, 16);
                        re_repl.backup_ports[pos] = backup_ss->backup_port;
                    }
                }

                if (re_repl.num_backup_servers > 0) {
                    re_repl.backup_ss_id = re_repl.backup_ss_ids[0];
                    strncpy(re_repl.backup_ip, re_repl.backup_ips[0], 16);
                    re_repl.backup_port = re_repl.backup_ports[0];

                    printf("NS: Requesting full re-replication from SS %d to %d backup targets\n",
                           curr->ss_id, re_repl.num_backup_servers);
                    if (send_response(curr->sock_fd, MSG_N2S_RE_REPLICATE_ALL, &re_repl, sizeof(re_repl)) >= 0) {
                        curr->pending_full_sync = false;
                    } else {
                        fprintf(stderr, "NS: Failed sending re-replication request to SS %d (will retry later)\n",
                                curr->ss_id);
                    }
                }
            }
        }
        curr = next;
    } while (curr != g_ss_list_head);
}

void* ss_handler_thread(void* arg) {
    SSThreadArg* ss_arg = (SSThreadArg*)arg;
    int ss_sock = ss_arg->sock_fd;
    char ss_ip_str[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &ss_arg->ss_addr.sin_addr, ss_ip_str, INET_ADDRSTRLEN);
    
    printf("SS: New connection from %s. Awaiting registration...\n", ss_ip_str);
    
    // 1. Receive Registration
    MsgHeader header;
    if (recv_header(ss_sock, &header) <= 0 || header.type != MSG_S2N_REGISTER) {
        fprintf(stderr, "SS: Failed to receive registration from %s. Closing.\n", ss_ip_str);
        close(ss_sock);
        free(arg);
        return NULL;
    }
    
    Req_SSRegister reg_payload;
    if (recv_payload(ss_sock, &reg_payload, sizeof(Req_SSRegister)) <= 0) {
        fprintf(stderr, "SS: Failed to receive reg payload from %s. Closing.\n", ss_ip_str);
        close(ss_sock);
        free(arg);
        return NULL;
    }

    // 2. Find or create SS node based on IP<->ID mapping
    StorageServer* ss_node = NULL;
    bool is_recovery = false;
    bool is_new_ss = false;

    pthread_mutex_lock(&g_ss_list_mutex);
    
    // Check if this IP has connected before (IP<->ID mapping)
    ss_node = get_ss_by_ip(reg_payload.ip, reg_payload.client_port);
    
    if (ss_node) {
        // Existing SS reconnecting - reuse same SS_ID
        is_recovery = true;
        printf("SS: Storage Server %d (%s:%d) RECONNECTED (reusing ID).\n", 
                ss_node->ss_id, ss_node->ip, ss_node->client_port);
        
        // Reactivate the node and update ports in case they changed
        ss_node->is_online = true;
        ss_node->is_syncing = false;
        ss_node->last_heartbeat = time(NULL);
        ss_node->sock_fd = ss_sock;
        ss_node->client_port = reg_payload.client_port;
        ss_node->backup_port = reg_payload.backup_port;  // Update replication port
        ss_node->distance_to_ns = reg_payload.distance_to_ns;
        ss_node->pending_full_sync = false;
        g_ss_active_count++;
        
    } else {
        // New SS - prepare node but DON'T add to list yet (wait for successful file list recv)
        is_new_ss = true;
        int new_ss_id = g_ss_id_counter++;
        
        printf("SS: Registering NEW Storage Server %d (%s:%d).\n", 
                new_ss_id, reg_payload.ip, reg_payload.client_port);
        
        ss_node = (StorageServer*)malloc(sizeof(StorageServer));
        memset(ss_node, 0, sizeof(StorageServer));
        ss_node->ss_id = new_ss_id;
        ss_node->sock_fd = ss_sock;
        strncpy(ss_node->ip, reg_payload.ip, 16);
        ss_node->client_port = reg_payload.client_port;
        ss_node->backup_port = reg_payload.backup_port;  // Store replication listener port
        ss_node->is_online = true;
        ss_node->is_syncing = false;
        ss_node->last_heartbeat = time(NULL);
        ss_node->distance_to_ns = reg_payload.distance_to_ns;
        ss_node->file_count = 0;
        ss_node->backup_ss_id = -1;
        ss_node->num_backup_servers = 0;
        for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
            ss_node->backup_ss_ids[i] = -1;
        }
        ss_node->pending_full_sync = false;
        
        // NOTE: Don't add to linked list yet - wait until file list is successfully received
    }
    
    pthread_mutex_unlock(&g_ss_list_mutex);
    
    // NOTE: Do NOT clean up file map entries on recovery!
    // primary_ss_id and backup_ss_id are FIXED at creation time and never change.
    // We just need to update the entries to ensure they exist with correct owner.
    
    // Receive file list and add to global hash table
    for (uint32_t i = 0; i < reg_payload.file_count; i++) {
        FileMetadata meta;
        if(recv_payload(ss_sock, &meta, sizeof(FileMetadata)) <= 0) {
            fprintf(stderr, "SS: Failed to receive file list from %s. Closing.\n", ss_ip_str);
            
            // FIX: Cleanup - if this was a new SS, free the node and don't add to list
            pthread_mutex_lock(&g_ss_list_mutex);
            if (is_new_ss) {
                printf("NS: Registration failed for new SS %d - cleaning up\n", ss_node->ss_id);
                free(ss_node);
                g_ss_id_counter--;  // Reclaim the ID
            } else {
                // Recovery SS - mark as offline
                ss_node->is_online = false;
                g_ss_active_count--;
            }
            pthread_mutex_unlock(&g_ss_list_mutex);
            
            close(ss_sock);
            free(arg);
            return NULL;
        }
        
        // FIX: Check if this file already exists - search by filename only first
        // Don't use meta.owner in search because it might be "unknown" from corrupted metadata
        FileMapNode* existing = NULL;
        
        // Search through all entries to find this filename with this SS as primary
        // (We can't rely on meta.owner being correct during recovery)
        if (is_recovery) {
            // On recovery, search all owners for this filename on this SS
            existing = file_map_table_search_by_ss_and_filename(g_file_map_table, ss_node->ss_id, meta.filename);
        } else {
            // On new registration, use the owner from meta
            existing = file_map_table_search(g_file_map_table, meta.owner, meta.filename);
        }
        
        if (existing) {
            // File already exists in file map
            if (existing->primary_ss_id == ss_node->ss_id) {
                // This SS is the designated primary
                int backup_ss_id = (ss_node->num_backup_servers > 0) ? ss_node->backup_ss_ids[0] : -1;
                
                // CRITICAL FIX: On recovery, preserve the existing owner if meta.owner is "unknown"
                const char* owner_to_use = existing->owner;  // Use existing owner by default
                
                if (!is_recovery || (strcmp(meta.owner, "unknown") != 0 && strlen(meta.owner) > 0)) {
                    // Not recovery, or recovery with valid owner - use meta.owner
                    owner_to_use = meta.owner;
                }
                
                file_map_table_insert(g_file_map_table, meta.filename, ss_node->ss_id, backup_ss_id, owner_to_use);
                printf("NS: SS %d (primary) re-registered file %s (owner: %s)\n", 
                       ss_node->ss_id, meta.filename, owner_to_use);
                
                // FIX: Ensure owner has access in Access Table (in case NS restarted)
                pthread_mutex_lock(&g_access_table_mutex);
                if (!user_ht_get_permission(g_access_table, owner_to_use, meta.filename)) {
                    user_ht_add_permission(g_access_table, owner_to_use, meta.filename, "rwo");
                    printf("NS: Restored access permissions for owner %s on file %s\n", owner_to_use, meta.filename);
                }
                pthread_mutex_unlock(&g_access_table_mutex);
            } else {
                // This SS is NOT the primary - it's a backup copy
                printf("NS: SS %d has backup copy of %s (primary is SS %d)\n",
                       ss_node->ss_id, meta.filename, existing->primary_ss_id);
                // Don't update - primary_ss_id should never change
            }
        } else {
            // New file not in file map - add it with this SS as primary
            int backup_ss_id = (ss_node->num_backup_servers > 0) ? ss_node->backup_ss_ids[0] : -1;
            
            // CRITICAL FIX: Don't add files with owner="unknown" to file map!
            if (strcmp(meta.owner, "unknown") == 0 || strlen(meta.owner) == 0) {
                fprintf(stderr, "NS: WARNING - SS %d trying to register file '%s' with owner='unknown' - SKIPPING\n",
                        ss_node->ss_id, meta.filename);
                fprintf(stderr, "NS: This file was likely not created through proper CREATE command\n");
                continue;  // Skip this file
            }
            
            file_map_table_insert(g_file_map_table, meta.filename, ss_node->ss_id, backup_ss_id, meta.owner);
            printf("NS: SS %d registered new file %s (owner: %s)\n", ss_node->ss_id, meta.filename, meta.owner);
            
            // FIX: Ensure owner has access in Access Table (in case NS restarted)
            pthread_mutex_lock(&g_access_table_mutex);
            if (!user_ht_get_permission(g_access_table, meta.owner, meta.filename)) {
                user_ht_add_permission(g_access_table, meta.owner, meta.filename, "rwo");
                printf("NS: Restored access permissions for owner %s on file %s\n", meta.owner, meta.filename);
            }
            pthread_mutex_unlock(&g_access_table_mutex);
        }
    }
    
    // FIX: Persist the updated access table to disk immediately
    // This ensures that if NS crashes, we don't lose the restored permissions
    pthread_mutex_lock(&g_access_table_mutex);
    user_ht_save(g_access_table, DB_PATH);
    pthread_mutex_unlock(&g_access_table_mutex);
    printf("NS: Persisted access table to disk after SS registration\n");

    // FIX: NOW add new SS to linked list (file list successfully received)
    pthread_mutex_lock(&g_ss_list_mutex);
    if (is_new_ss) {
        // Add to circular linked list
        if (g_ss_list_head == NULL) {
            // First SS
            g_ss_list_head = ss_node;
            ss_node->next = ss_node; // Points to itself
        } else {
            // Insert at head and maintain circular structure
            StorageServer* tail = get_prev_ss(g_ss_list_head);
            ss_node->next = g_ss_list_head;
            tail->next = ss_node;
            g_ss_list_head = ss_node;
        }
        
        g_ss_count++;
        g_ss_active_count++;
        printf("NS: Successfully added SS %d to active list\n", ss_node->ss_id);
    }
    
    // Update file_count based on files reported by SS
    ss_node->file_count = reg_payload.file_count;
    printf("NS: SS %d reported %d files. file_count set to %d.\n", 
           ss_node->ss_id, reg_payload.file_count, ss_node->file_count);
    
    // Update backup assignments for all SSs (each backs up prev in circular list)
    recompute_backup_assignments_locked();
    
    // FIX: If recovering, we don't need to trigger full replication to backup yet.
    // The recovery sync (FROM backup) will ensure we have the latest data.
    // Pushing our (potentially stale) data to backup immediately is dangerous/wasteful.
    if (is_recovery) {
        ss_node->pending_full_sync = false;
    }

    pthread_mutex_unlock(&g_ss_list_mutex);
    
    // 3. Send ACK with backup assignment info
    Res_SSRegisterAck ack;
    memset(&ack, 0, sizeof(ack));
    ack.new_ss_id = ss_node->ss_id;
    ack.must_recover = is_recovery;
    ack.backup_of_ss_id = (ss_node->num_backup_servers > 0) ? ss_node->backup_ss_ids[0] : -1;
    ack.num_backup_servers = ss_node->num_backup_servers;
    
    // Provide the SS where THIS SS should send replications TO
    // This is the SS that this SS backs up (ss_node->backup_ss_id)
    pthread_mutex_lock(&g_ss_list_mutex);
    if (ss_node->num_backup_servers > 0) {
        StorageServer* replication_target = get_ss_by_id(ss_node->backup_ss_ids[0]);
        if (replication_target) {
            strncpy(ack.backup_ss_ip, replication_target->ip, 16);
            ack.backup_ss_port = replication_target->backup_port;
            printf("NS: Informing SS %d to send replications to SS %d at %s:%d\n",
                   ss_node->ss_id, replication_target->ss_id, replication_target->ip, replication_target->backup_port);
        } else {
            strncpy(ack.backup_ss_ip, "", 16);
            ack.backup_ss_port = 0;
        }
    } else {
        // No backup assigned (single SS case)
        strncpy(ack.backup_ss_ip, "", 16);
        ack.backup_ss_port = 0;
        printf("NS: SS %d has no replication target assigned\n", ss_node->ss_id);
    }

    for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
        ack.backup_ss_ids[i] = -1;
        ack.backup_ss_ports[i] = 0;
        strncpy(ack.backup_ss_ips[i], "", 16);
    }
    for (int i = 0; i < ss_node->num_backup_servers && i < MAX_BACKUP_SERVERS; i++) {
        int backup_id = ss_node->backup_ss_ids[i];
        StorageServer* backup = get_ss_by_id(backup_id);
        ack.backup_ss_ids[i] = backup_id;
        if (backup) {
            strncpy(ack.backup_ss_ips[i], backup->ip, 16);
            ack.backup_ss_ports[i] = backup->backup_port;
        }
    }
    pthread_mutex_unlock(&g_ss_list_mutex);
    
    send_response(ss_sock, MSG_N2S_REGISTER_ACK, &ack, sizeof(ack));

    // Inform other online SSs about updated backup assignments AFTER ACK to avoid
    // interfering with the registration handshake. Skip notifying the newly
    // registered SS because the ACK already contains its replication target info.
    // Also skip if recovering, to prevent premature re-replication before sync.
    pthread_mutex_lock(&g_ss_list_mutex);
    notify_backup_assignments_locked((is_new_ss || is_recovery) ? ss_node : NULL);
    pthread_mutex_unlock(&g_ss_list_mutex);
    
    // 4. Handle recovery synchronization via NS coordination
    if (is_recovery) {
        // This SS is recovering - need to sync from the SS that was backing it up
        pthread_mutex_lock(&g_ss_list_mutex);
        // FIX: Get the SS that HAS backups OF this SS (not the SS that this SS backs up!)
        StorageServer* backup_source_ss = get_ss_backing_up(ss_node);
        
        if (backup_source_ss && backup_source_ss->is_online) {
            printf("NS: Initiating recovery sync for SS %d from backup source SS %d\n", 
                   ss_node->ss_id, backup_source_ss->ss_id);
            
            // Block both SSs during sync
            ss_node->is_syncing = true;
            backup_source_ss->is_syncing = true;
            pthread_mutex_unlock(&g_ss_list_mutex);
            
            // Send sync command to backup (sending SS) FIRST
            // This is sent on backup_source_ss's own handler thread socket
            Req_SyncFromBackup sync_from_backup;
            sync_from_backup.target_ss_id = ss_node->ss_id;
            strncpy(sync_from_backup.target_ip, ss_node->ip, 16);
            sync_from_backup.target_port = ss_node->backup_port;  // Use replication port!
            send_response(backup_source_ss->sock_fd, MSG_N2S_SYNC_FROM_BACKUP, &sync_from_backup, sizeof(sync_from_backup));
            
            // DON'T wait for ACK from backup - it will take a long time
            // The backup will send ACK and then start transferring files
            
            // Send sync command to primary (receiving SS)
            // This is sent on the reconnecting SS's socket (ss_sock)
            Req_SyncToPrimary sync_to_primary;
            sync_to_primary.backup_ss_id = backup_source_ss->ss_id;
            strncpy(sync_to_primary.backup_ip, backup_source_ss->ip, 16);
            sync_to_primary.backup_port = backup_source_ss->backup_port;  // Use replication port!
            send_response(ss_sock, MSG_N2S_SYNC_TO_PRIMARY, &sync_to_primary, sizeof(sync_to_primary));
            
            // Wait for ACK from primary only (it's quick)
            MsgHeader ack_hdr;
            int ack_result = recv_header(ss_sock, &ack_hdr);
            if (ack_result <= 0 || ack_hdr.type != MSG_S2N_ACK_OK) {
                printf("NS: Warning - did not receive ACK from primary SS %d\n", ss_node->ss_id);
            }
            
            printf("NS: Recovery sync initiated. Both SSs will perform direct transfer.\n");
            
            // Clear is_syncing flags after a reasonable timeout
            // SSs perform direct transfer which NS doesn't monitor
            // We'll clear flags immediately since SSs handle their own sync state
            pthread_mutex_lock(&g_ss_list_mutex);
            ss_node->is_syncing = false;
            backup_source_ss->is_syncing = false;
            pthread_mutex_unlock(&g_ss_list_mutex);
        } else {
            pthread_mutex_unlock(&g_ss_list_mutex);
            printf("NS: Backup source SS not available for recovery sync\n");
        }
    }
    
    // 5. Check if this reconnecting SS is a BACKUP target for any primary.
    // If yes, trigger re-replication from that primary to this backup.
    if (is_recovery) {
        pthread_mutex_lock(&g_ss_list_mutex);

        StorageServer* primary_ss = NULL;
        if (g_ss_list_head) {
            StorageServer* probe = g_ss_list_head;
            do {
                if (probe != ss_node && probe->is_online) {
                    for (int i = 0; i < probe->num_backup_servers; i++) {
                        if (probe->backup_ss_ids[i] == ss_node->ss_id) {
                            primary_ss = probe;
                            break;
                        }
                    }
                }
                if (primary_ss) break;
                probe = probe->next;
            } while (probe != g_ss_list_head);
        }
        
        if (primary_ss && primary_ss != ss_node && primary_ss->is_online) {
            printf("NS: SS %d is backup for SS %d. Initiating re-replication.\n", 
                   ss_node->ss_id, primary_ss->ss_id);
            
            // Block both SSs during sync
            ss_node->is_syncing = true;
            primary_ss->is_syncing = true;
            pthread_mutex_unlock(&g_ss_list_mutex);
            
            // Send re-replicate command to primary
            Req_ReReplicate re_repl;
            re_repl.backup_ss_id = ss_node->ss_id;
            strncpy(re_repl.backup_ip, ss_node->ip, 16);
            re_repl.backup_port = ss_node->backup_port;
            re_repl.num_backup_servers = 1;
            for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
                re_repl.backup_ss_ids[i] = -1;
                re_repl.backup_ports[i] = 0;
                strncpy(re_repl.backup_ips[i], "", 16);
            }
            re_repl.backup_ss_ids[0] = ss_node->ss_id;
            strncpy(re_repl.backup_ips[0], ss_node->ip, 16);
            re_repl.backup_ports[0] = ss_node->backup_port;
            send_response(primary_ss->sock_fd, MSG_N2S_RE_REPLICATE_ALL, &re_repl, sizeof(re_repl));
            
            // Wait for ACK from primary
            MsgHeader ack_hdr;
            recv_header(primary_ss->sock_fd, &ack_hdr);
            
            printf("NS: Re-replication initiated. Primary will send all files to backup.\n");
            
            // Clear is_syncing flags immediately since SSs handle their own sync state
            pthread_mutex_lock(&g_ss_list_mutex);
            ss_node->is_syncing = false;
            primary_ss->is_syncing = false;
            pthread_mutex_unlock(&g_ss_list_mutex);
        } else {
            pthread_mutex_unlock(&g_ss_list_mutex);
        }
    }
    
    // 6. Heartbeat/Command Loop
    struct pollfd pfd;
    pfd.fd = ss_sock;
    pfd.events = POLLIN;
    
    while(ss_node->is_online) {
        // Poll with timeout
        int ret = poll(&pfd, 1, HEARTBEAT_TIMEOUT * 1000);
        
        if (ret < 0) {
            perror("SS: poll failed");
            break;
        }
        
        if (ret == 0) {
            // Timeout
            fprintf(stderr, "SS: Heartbeat timeout from %d (%s). Marking as offline.\n",
                    ss_node->ss_id, ss_node->ip);
            break; 
        }
        
        if (pfd.revents & POLLIN) {
            // Data available
            if (recv_header(ss_sock, &header) <= 0) {
                fprintf(stderr, "SS: Disconnected %d (%s).\n", ss_node->ss_id, ss_node->ip);
                break;
            }
            
            // Handle message
            switch(header.type) {
                case MSG_S2N_HEARTBEAT:
                    pthread_mutex_lock(&g_ss_list_mutex);
                    ss_node->last_heartbeat = time(NULL);
                    pthread_mutex_unlock(&g_ss_list_mutex);
                    break;
                
                default:
                    fprintf(stderr, "SS: Unknown msg type %d from %s\n", 
                            header.type, ss_node->ip);
                    // Clear payload
                    if (header.payload_len > 0) {
                        char* junk = (char*)malloc(header.payload_len);
                        if (junk) {
                            recv_payload(ss_sock, junk, header.payload_len);
                            free(junk);
                        }
                    }
            }
        }
    }

    // 5. Cleanup on disconnect - MARK INACTIVE, DON'T FREE
    pthread_mutex_lock(&g_ss_list_mutex);
    ss_node->is_online = false;
    ss_node->is_syncing = false;
    ss_node->sock_fd = -1;
    g_ss_active_count--;
    printf("NS: SS %d marked INACTIVE (total:%d, active:%d)\n", 
           ss_node->ss_id, g_ss_count, g_ss_active_count);
    pthread_mutex_unlock(&g_ss_list_mutex);
    
    close(ss_sock);
    free(arg);
    printf("SS: Handler thread for %d (%s) terminated.\n", ss_node->ss_id, ss_ip_str);
    return NULL;
}

void check_ss_heartbeats() {
    // This is a backup check, in case the poll() loop fails
    pthread_mutex_lock(&g_ss_list_mutex);
    
    if (!g_ss_list_head) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        return;
    }
    
    StorageServer* curr = g_ss_list_head;
    do {
        if (curr->is_online && (time(NULL) - curr->last_heartbeat > HEARTBEAT_TIMEOUT)) {
            fprintf(stderr, "SS Monitor: Found dead SS %d (%s). Marking offline.\n",
                    curr->ss_id, curr->ip);
            curr->is_online = false;
            curr->is_syncing = false;
            g_ss_active_count--;
            if (curr->sock_fd != -1) {
                close(curr->sock_fd); // Forcibly close socket
                curr->sock_fd = -1;
            }
        }
        curr = curr->next;
    } while (curr != g_ss_list_head);
    
    pthread_mutex_unlock(&g_ss_list_mutex);
}

static StorageServer* find_online_backup_for_primary_locked(StorageServer* primary_ss) {
    if (!primary_ss) return NULL;
    for (int i = 0; i < primary_ss->num_backup_servers; i++) {
        StorageServer* backup = get_ss_by_id(primary_ss->backup_ss_ids[i]);
        if (backup && backup->is_online) {
            return backup;
        }
    }
    return NULL;
}

StorageServer* find_ss_for_file(const char* owner, const char* filename) {
    StorageServer* primary_ss = NULL;
    StorageServer* backup_ss = NULL;
    
    // 1. Check cache (cache key should include owner)
    char cache_key[MAX_USERNAME + MAX_FILENAME + 2];
    snprintf(cache_key, sizeof(cache_key), "%s:%s", owner, filename);
    
    pthread_mutex_lock(&g_cache_mutex);
    primary_ss = (StorageServer*)lru_cache_get(g_file_cache, cache_key);
    pthread_mutex_unlock(&g_cache_mutex);
    
    if (primary_ss && primary_ss->is_online) {
        return primary_ss;
    }

    // 2. Cache miss or SS is down. Look up file in hash table (has internal locking)
    FileMapNode* file_node = file_map_table_search(g_file_map_table, owner, filename);
    
    if (!file_node) {
        // File not found in hash table
        return NULL;
    }
    
    int primary_ss_id = file_node->primary_ss_id;
    
    // 3. Find the primary SS by ID
    pthread_mutex_lock(&g_ss_list_mutex);
    primary_ss = get_ss_by_id(primary_ss_id);

    if (primary_ss && primary_ss->is_online) {
        // Found online primary. Update cache (use owner:filename as key)
        pthread_mutex_lock(&g_cache_mutex);
        lru_cache_put(g_file_cache, cache_key, primary_ss);
        pthread_mutex_unlock(&g_cache_mutex);
        
        pthread_mutex_unlock(&g_ss_list_mutex);
        return primary_ss;
    }
    
    // 4. Primary is down. Try assigned backups in order.
    backup_ss = find_online_backup_for_primary_locked(primary_ss);
    if (backup_ss) {
        fprintf(stderr, "SS: Primary %d for '%s:%s' is down. Using backup %d.\n",
                primary_ss_id, owner, filename, backup_ss->ss_id);
        pthread_mutex_unlock(&g_ss_list_mutex);
        return backup_ss;
    }
    
    // 5. Both are down
    pthread_mutex_unlock(&g_ss_list_mutex);
    return NULL;
}

StorageServer* find_ss_for_checkpoint(const char* owner, const char* filename) {
    // For checkpoint operations: Try primary first, then backup if primary is down
    // Checkpoints are NOT replicated, so we need to check where they exist
    
    // 1. Look up file in hash table
    FileMapNode* file_node = file_map_table_search(g_file_map_table, owner, filename);
    
    if (!file_node) {
        // File not found in hash table
        return NULL;
    }
    
    int primary_ss_id = file_node->primary_ss_id;
    
    // 2. Try primary SS first
    pthread_mutex_lock(&g_ss_list_mutex);
    StorageServer* primary_ss = get_ss_by_id(primary_ss_id);
    
    if (primary_ss && primary_ss->is_online) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        // Primary is online - use it (checkpoints are created on primary)
        return primary_ss;
    }
    
    // 3. Primary is down, try assigned backups in order
    StorageServer* backup_ss = find_online_backup_for_primary_locked(primary_ss);
    if (backup_ss) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        return backup_ss;
    }
    
    // 4. Both are down
    pthread_mutex_unlock(&g_ss_list_mutex);
    return NULL;
}

StorageServer* get_ss_for_new_file(const char* filename) {
    // Use round-robin load balancing: select SS with fewest files
    pthread_mutex_lock(&g_ss_list_mutex);
    
    if (!g_ss_list_head) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        fprintf(stderr, "NS: No storage servers registered.\n");
        return NULL;
    }
    
    StorageServer* selected = NULL;
    int min_count = INT_MAX;
    
    // Iterate through circular list to find SS with minimum file_count
    StorageServer* curr = g_ss_list_head;
    do {
        if (curr->is_online && !curr->is_syncing && curr->file_count < min_count) {
            min_count = curr->file_count;
            selected = curr;
        }
        curr = curr->next;
    } while (curr != g_ss_list_head);
    
    // Increment file_count for the selected SS
    if (selected) {
        selected->file_count++;
        printf("NS: Selected SS %d for new file (file_count now: %d)\n", 
               selected->ss_id, selected->file_count);
    } else {
        fprintf(stderr, "NS: No available Storage Server for new file.\n");
    }
    
    pthread_mutex_unlock(&g_ss_list_mutex);
    return selected;
}

int refresh_file_metadata_from_ss(const char* owner, const char* filename) {
    // This function is deprecated - metadata is no longer cached in hash table
    // Just verify file exists in mapping (has internal locking) - use owner+filename
    FileMapNode* file_node = file_map_table_search(g_file_map_table, owner, filename);
    
    return (file_node != NULL) ? 0 : -1;
}

// Get metadata from SS without caching in hash table
// Returns 0 on success, -1 on failure
// Caller must provide a FileMetadata* to store result
int get_file_metadata_from_ss(const char* owner, const char* filename, FileMetadata* out_meta) {
    if (!owner || !filename || !out_meta) {
        return -1;
    }
    
    // 1. Find which SS has this file (has internal locking) - use owner+filename
    FileMapNode* file_node = file_map_table_search(g_file_map_table, owner, filename);
    if (!file_node) {
        return -1; // File not found
    }
    int ss_id = file_node->primary_ss_id;
    
    // 2. Find the SS node
    pthread_mutex_lock(&g_ss_list_mutex);
    StorageServer* ss = g_ss_list_head;
    while (ss && ss->ss_id != ss_id) {
        ss = ss->next;
    }
    if (!ss || !ss->is_online) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        return -1; // SS offline
    }
    
    // 3. Connect to SS
    int ss_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (ss_sock < 0) {
        pthread_mutex_unlock(&g_ss_list_mutex);
        return -1;
    }
    
    struct sockaddr_in ss_addr;
    ss_addr.sin_family = AF_INET;
    ss_addr.sin_port = htons(ss->client_port);
    inet_pton(AF_INET, ss->ip, &ss_addr.sin_addr);
    pthread_mutex_unlock(&g_ss_list_mutex);
    
    if (connect(ss_sock, (struct sockaddr*)&ss_addr, sizeof(ss_addr)) < 0) {
        close(ss_sock);
        return -1;
    }
    
    // 4. Send info request
    Req_FileOp req;
    memset(&req, 0, sizeof(req));
    strncpy(req.filename, filename, MAX_FILENAME - 1);
    req.filename[MAX_FILENAME - 1] = '\0';
    
    if (send_response(ss_sock, MSG_N2S_GET_INFO, &req, sizeof(req)) < 0) {
        close(ss_sock);
        return -1;
    }
    
    // 5. Receive response
    MsgHeader header;
    if (recv_header(ss_sock, &header) <= 0) {
        close(ss_sock);
        return -1;
    }
    
    if (header.type != MSG_S2N_FILE_INFO_RES) {
        close(ss_sock);
        return -1; // Error or unexpected response
    }
    
    if (recv_payload(ss_sock, out_meta, header.payload_len) <= 0) {
        close(ss_sock);
        return -1;
    }
    
    close(ss_sock);
    return 0;
}

// Helper structure for format_file_list iterator
typedef struct {
    char** buffer_ptr;
    size_t* buf_size_ptr;
    UserHashTable* access_table;
    const char* username;
    bool list_all;
    bool long_format;
} FormatFileListContext;

// Iterator callback for format_file_list
static void format_file_list_callback(const FileMapNode* node, void* user_data) {
    FormatFileListContext* ctx = (FormatFileListContext*)user_data;
    
    bool has_access = false;
    if (ctx->list_all) {
        has_access = true;
    } else {
        // FIX: User can only see files they own OR have been granted access to
        // Check if user is the owner
        if (strcmp(node->owner, ctx->username) == 0) {
            has_access = true;
        } else {
            // Not the owner - check if they have been granted access
            pthread_mutex_lock(&g_access_table_mutex);
            char* perms = user_ht_get_permission(ctx->access_table, ctx->username, node->filename);
            if (perms) has_access = true;
            pthread_mutex_unlock(&g_access_table_mutex);
        }
    }
    
    if (has_access) {
        char line[MAX_PATH + 200];
        if (ctx->long_format) {
            // Query SS for fresh metadata
            // Note: We already have node->primary_ss_id from the iteration
            // Don't call get_file_metadata_from_ss() as it would cause deadlock
            // (iterate holds all locks, get_file_metadata calls search which needs a lock)
            
            FileMetadata meta;
            int ss_id = node->primary_ss_id;
            
            // Get SS connection info
            pthread_mutex_lock(&g_ss_list_mutex);
            StorageServer* ss = g_ss_list_head;
            while (ss && ss->ss_id != ss_id) {
                ss = ss->next;
            }
            
            bool got_metadata = false;
            if (ss && ss->is_online) {
                // Connect to SS
                int ss_sock = socket(AF_INET, SOCK_STREAM, 0);
                if (ss_sock >= 0) {
                    struct sockaddr_in ss_addr;
                    ss_addr.sin_family = AF_INET;
                    ss_addr.sin_port = htons(ss->client_port);
                    inet_pton(AF_INET, ss->ip, &ss_addr.sin_addr);
                    pthread_mutex_unlock(&g_ss_list_mutex);
                    
                    if (connect(ss_sock, (struct sockaddr*)&ss_addr, sizeof(ss_addr)) == 0) {
                        // Send info request
                        Req_FileOp req;
                        memset(&req, 0, sizeof(req));
                        strncpy(req.filename, node->filename, MAX_FILENAME - 1);
                        req.filename[MAX_FILENAME - 1] = '\0';
                        
                        if (send_response(ss_sock, MSG_N2S_GET_INFO, &req, sizeof(req)) >= 0) {
                            // Receive response
                            MsgHeader header;
                            if (recv_header(ss_sock, &header) > 0 && 
                                header.type == MSG_S2N_FILE_INFO_RES) {
                                if (recv_payload(ss_sock, &meta, header.payload_len) > 0) {
                                    got_metadata = true;
                                }
                            }
                        }
                    }
                    close(ss_sock);
                    pthread_mutex_lock(&g_ss_list_mutex);  // Re-acquire for backup check
                } else {
                    pthread_mutex_unlock(&g_ss_list_mutex);
                    pthread_mutex_lock(&g_ss_list_mutex);  // Re-acquire for backup check
                }
            }
            
            // FIX: If primary failed and backup exists, try backup SS
            if (!got_metadata && node->backup_ss_id != -1) {
                StorageServer* backup_ss = g_ss_list_head;
                while (backup_ss && backup_ss->ss_id != node->backup_ss_id) {
                    backup_ss = backup_ss->next;
                }
                
                if (backup_ss && backup_ss->is_online) {
                    pthread_mutex_unlock(&g_ss_list_mutex);
                    int ss_sock = socket(AF_INET, SOCK_STREAM, 0);
                    if (ss_sock >= 0) {
                        struct sockaddr_in ss_addr;
                        ss_addr.sin_family = AF_INET;
                        ss_addr.sin_port = htons(backup_ss->client_port);
                        inet_pton(AF_INET, backup_ss->ip, &ss_addr.sin_addr);
                        
                        if (connect(ss_sock, (struct sockaddr*)&ss_addr, sizeof(ss_addr)) == 0) {
                            Req_FileOp req;
                            memset(&req, 0, sizeof(req));
                            strncpy(req.filename, node->filename, MAX_FILENAME - 1);
                            req.filename[MAX_FILENAME - 1] = '\0';
                            
                            if (send_response(ss_sock, MSG_N2S_GET_INFO, &req, sizeof(req)) >= 0) {
                                MsgHeader header;
                                if (recv_header(ss_sock, &header) > 0 && 
                                    header.type == MSG_S2N_FILE_INFO_RES) {
                                    if (recv_payload(ss_sock, &meta, header.payload_len) > 0) {
                                        got_metadata = true;
                                        ss_id = node->backup_ss_id;  // Show backup SS ID
                                    }
                                }
                            }
                        }
                        close(ss_sock);
                    }
                } else {
                    pthread_mutex_unlock(&g_ss_list_mutex);
                }
            } else {
                pthread_mutex_unlock(&g_ss_list_mutex);
            }
            
            if (got_metadata) {
                char time_str[64];
                struct tm local_tm;
                localtime_r(&meta.last_access_time, &local_tm);
                strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M", &local_tm);
                // FIX: Show both primary and backup SS IDs
                snprintf(line, sizeof(line), "%-30s | %-10s | %-8llu | %-20s | SS_%-3d | Backup_SS_%-3d\n",
                         node->filename,
                         node->owner,
                         (unsigned long long)meta.size_bytes,
                         time_str,
                         node->primary_ss_id,
                         node->backup_ss_id);
            } else {
                // If metadata fetch fails, show minimal info
                snprintf(line, sizeof(line), "%-30s | %-10s | %-8s | %-20s | SS_%-3d | Backup_SS_%-3d\n",
                         node->filename,
                         node->owner,
                         "N/A",
                         "N/A",
                         node->primary_ss_id,
                         node->backup_ss_id);
            }
        } else {
            snprintf(line, sizeof(line), "-> %s\n", node->filename);
        }
        
        // Check if buffer needs resizing
        if (strlen(*(ctx->buffer_ptr)) + strlen(line) + 1 > *(ctx->buf_size_ptr)) {
            size_t new_size = *(ctx->buf_size_ptr) * 2;
            char* new_buffer = (char*)realloc(*(ctx->buffer_ptr), new_size);
            if (new_buffer) {
                *(ctx->buffer_ptr) = new_buffer;
                *(ctx->buf_size_ptr) = new_size;
            }
        }
        strcat(*(ctx->buffer_ptr), line);
    }
}

char* format_file_list(UserHashTable* access_table, const char* username, const char* flags) {
    bool list_all = (strstr(flags, "a") != NULL);
    bool long_format = (strstr(flags, "l") != NULL);
    
    size_t buf_size = 4096;
    char* buffer = (char*)malloc(buf_size);
    buffer[0] = '\0';
    
    if (long_format) {
        snprintf(buffer, buf_size, "%-30s | %-10s | %-8s | %-20s | %-25s\n",
                 "Filename", "Owner", "Size", "Last Access", "SS_ID");
        strncat(buffer, "--------------------------------------------------------------------------------------------------------\n", buf_size - strlen(buffer) - 1);
    }

    // Set up context for iterator
    FormatFileListContext ctx = {
        .buffer_ptr = &buffer,
        .buf_size_ptr = &buf_size,
        .access_table = access_table,
        .username = username,
        .list_all = list_all,
        .long_format = long_format
    };
    
    // Iterate over all files in the hash table
    file_map_table_iterate(g_file_map_table, format_file_list_callback, &ctx);
    
    return buffer;
}

int get_backup_targets_for_ss(int primary_ss_id, int* out_ids, int max_ids) {
    if (!out_ids || max_ids <= 0) return 0;

    int copied = 0;
    pthread_mutex_lock(&g_ss_list_mutex);
    StorageServer* primary = get_ss_by_id(primary_ss_id);
    if (primary) {
        for (int i = 0; i < primary->num_backup_servers && copied < max_ids; i++) {
            int id = primary->backup_ss_ids[i];
            if (id <= 0) continue;
            bool dup = false;
            for (int j = 0; j < copied; j++) {
                if (out_ids[j] == id) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out_ids[copied++] = id;
            }
        }
    }
    pthread_mutex_unlock(&g_ss_list_mutex);
    return copied;
}

int reset_backup_topology(int new_num_backup_servers, char* status_buf, size_t status_buf_len) {
    if (new_num_backup_servers < 0 || new_num_backup_servers > MAX_BACKUP_SERVERS) {
        if (status_buf && status_buf_len > 0) {
            snprintf(status_buf, status_buf_len,
                     "Invalid numBackupServers=%d. Allowed range: 0-%d",
                     new_num_backup_servers, MAX_BACKUP_SERVERS);
        }
        return -1;
    }

    pthread_mutex_lock(&g_ss_list_mutex);
    g_num_backup_servers = new_num_backup_servers;
    int applied_num_backup_servers = g_num_backup_servers;

    recompute_backup_assignments_locked();

    StorageServer* curr = g_ss_list_head;
    if (curr) {
        do {
            curr->pending_full_sync = true;
            curr = curr->next;
        } while (curr != g_ss_list_head);
    }

    notify_backup_assignments_locked(NULL);

    int total = g_ss_count;
    int active = g_ss_active_count;
    pthread_mutex_unlock(&g_ss_list_mutex);

    if (status_buf && status_buf_len > 0) {
        snprintf(status_buf, status_buf_len,
                 "Topology reset complete: numBackupServers=%d, totalSS=%d, activeSS=%d. Full redistribution and re-sync initiated.",
                 applied_num_backup_servers, total, active);
    }

    return 0;
}