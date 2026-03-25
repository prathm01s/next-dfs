#include "ss_replicator.h"
#include "ss_globals.h"
#include "ss_logger.h"
#include "../common/net_utils.h" // <--- FIX 1: ADDED THIS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sendfile.h>
#include <errno.h>

static pthread_t g_repl_thread;

// Simple in-memory retry counter (not persisted). Could be replaced with a more robust structure.
static int retry_counts[1024]; // Hash by filename simple modulo below; assumes small number of distinct files in flight

static unsigned _hash_filename(const char* fn) {
    unsigned h = 0; while (*fn) { h = (h * 131) + (unsigned char)*fn++; } return h;
}

static void _do_replication_update(const char* filename) {
    // Snapshot backup targets under lock
    pthread_mutex_lock(&g_backup_config_mutex);
    int backup_count = g_backup_count;
    if (backup_count < 0) backup_count = 0;
    if (backup_count > MAX_BACKUP_SERVERS) backup_count = MAX_BACKUP_SERVERS;
    int backup_ports[MAX_BACKUP_SERVERS];
    char backup_ips[MAX_BACKUP_SERVERS][16];
    for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
        backup_ports[i] = g_backup_ports[i];
        strncpy(backup_ips[i], g_backup_ips[i], 16);
        backup_ips[i][15] = '\0';
    }
    pthread_mutex_unlock(&g_backup_config_mutex);
    
    if (backup_count <= 0) {
        ss_log("REPL: No backup assigned, skipping replication for %s", filename);
        return;
    }
    
    // CRITICAL FIX: Check if this is a backup file - don't replicate backups!
    // This prevents backup-of-backup cascading
    FileMetadataNode* check_meta = metadata_table_get(g_metadata_table, filename);
    if (check_meta) {
        if (check_meta->is_backup) {
            ss_log("REPL: Skipping backup file %s (not replicating backups to prevent cascading)", filename);
            free(check_meta);
            return;
        }
        free(check_meta);
    }
    
    char filepath[MAX_PATH];
    snprintf(filepath, sizeof(filepath), "%s/%s", SS_FILES_DIR, filename);
    
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) {
        ss_log("REPL: Failed to open file for replication: %s", filename);
        return;
    }
    
    struct stat file_stat;
    if (fstat(fd, &file_stat) < 0) {
        ss_log("REPL: Failed to fstat file: %s", filename);
        close(fd);
        return;
    }

    // 1. Build replication request once
    Req_Replicate req;
    
    // --- FIX 2: Use MAX_FILENAME ---
    strncpy(req.filename, filename, MAX_FILENAME - 1);
    req.filename[MAX_FILENAME - 1] = '\0';

    req.file_size = file_stat.st_size;
    
    // FIX: Get owner from metadata table and include it
    // CRITICAL: Metadata MUST exist for files being replicated
    FileMetadataNode* meta = metadata_table_get(g_metadata_table, filename);
    if (!meta) {
        // FATAL ERROR: File exists but has no metadata!
        // This should NEVER happen if the code is working correctly.
        ss_log("FATAL ERROR: File '%s' is being replicated but has NO metadata entry!", filename);
        ss_log("FATAL ERROR: This indicates a serious bug - metadata should be inserted before replication");
        ss_log("FATAL ERROR: Aborting replication for this file to prevent propagating bad data");
        close(fd);
        return;
    }
    
    strncpy(req.owner, meta->owner, MAX_USERNAME - 1);
    req.owner[MAX_USERNAME - 1] = '\0';
    free(meta);
    ss_log("REPL: Replicating %s (owner: %s, size: %llu)", filename, req.owner, (unsigned long long)req.file_size);
    
    int failed_targets = 0;
    for (int i = 0; i < backup_count; i++) {
        if (strlen(backup_ips[i]) == 0 || backup_ports[i] == 0) continue;

        int sock = connect_to_server(backup_ips[i], backup_ports[i]);
        if (sock < 0) {
            ss_log("REPL: Could not connect to backup target at %s:%d", backup_ips[i], backup_ports[i]);
            failed_targets++;
            continue;
        }

        ss_log("REPL: Connected to backup target %s:%d. Replicating update for %s...",
               backup_ips[i], backup_ports[i], filename);

        if (send_response(sock, MSG_S2S_REPLICATE_FILE, &req, sizeof(req)) < 0) {
            ss_log("REPL: Failed sending replicate header for %s", filename);
            close(sock);
            failed_targets++;
            continue;
        }

        off_t offset = 0;
        lseek(fd, 0, SEEK_SET);
        ssize_t sent_bytes = sendfile(sock, fd, &offset, file_stat.st_size);
        if (sent_bytes != file_stat.st_size) {
            ss_log("REPL: Error replicating file %s to %s:%d. Sent %ld, expected %ld",
                   filename, backup_ips[i], backup_ports[i], sent_bytes, file_stat.st_size);
            close(sock);
            failed_targets++;
            continue;
        }

        MsgHeader ack_header;
        if (recv_header(sock, &ack_header) <= 0 || ack_header.type != MSG_S2S_ACK) {
            ss_log("REPL: Failed ACK for file %s from %s:%d", filename, backup_ips[i], backup_ports[i]);
            close(sock);
            failed_targets++;
            continue;
        }

        ss_log("REPL: ACK received for file %s from %s:%d", filename, backup_ips[i], backup_ports[i]);
        close(sock);
    }

    if (failed_targets > 0) {
        unsigned idx = _hash_filename(filename) % (sizeof(retry_counts)/sizeof(int));
        if (retry_counts[idx] < 5) {
            retry_counts[idx]++;
            ss_log("REPL: Re-queueing %s for retry attempt %d (%d target failures)",
                   filename, retry_counts[idx], failed_targets);
            repl_queue_push(&g_repl_queue, filename, MSG_S2S_REPLICATE_FILE);
        } else {
            ss_log("REPL: Giving up on %s after %d failed attempts", filename, retry_counts[idx]);
        }
    }

    close(fd);
}

static void _do_replication_delete(const char* filename) {
    int backup_count;
    int backup_ports[MAX_BACKUP_SERVERS];
    char backup_ips[MAX_BACKUP_SERVERS][16];

    pthread_mutex_lock(&g_backup_config_mutex);
    backup_count = g_backup_count;
    if (backup_count < 0) backup_count = 0;
    if (backup_count > MAX_BACKUP_SERVERS) backup_count = MAX_BACKUP_SERVERS;
    for (int i = 0; i < MAX_BACKUP_SERVERS; i++) {
        backup_ports[i] = g_backup_ports[i];
        strncpy(backup_ips[i], g_backup_ips[i], 16);
        backup_ips[i][15] = '\0';
    }
    pthread_mutex_unlock(&g_backup_config_mutex);

    if (backup_count <= 0) {
        ss_log("REPL: No backup assigned, skipping delete replication for %s", filename);
        return;
    }

    Req_FileOp req;

    // --- FIX 3: Use MAX_FILENAME ---
    strncpy(req.filename, filename, MAX_FILENAME - 1);
    req.filename[MAX_FILENAME - 1] = '\0';
    
    for (int i = 0; i < backup_count; i++) {
        if (strlen(backup_ips[i]) == 0 || backup_ports[i] == 0) continue;

        int sock = connect_to_server(backup_ips[i], backup_ports[i]);
        if (sock < 0) {
            ss_log("REPL: Could not connect to backup target %s:%d for DELETE %s",
                   backup_ips[i], backup_ports[i], filename);
            continue;
        }

        ss_log("REPL: Connected to backup target %s:%d. Replicating delete for %s...",
               backup_ips[i], backup_ports[i], filename);
         if (send_response(sock, MSG_S2S_DELETE_FILE, &req, sizeof(req)) < 0) {
             ss_log("REPL: Failed sending delete for %s to %s:%d",
                 filename, backup_ips[i], backup_ports[i]);
             close(sock);
             continue;
         }

        MsgHeader ack_header;
        if (recv_header(sock, &ack_header) <= 0 || ack_header.type != MSG_S2S_ACK) {
            ss_log("REPL: Failed ACK for delete %s from %s:%d", filename, backup_ips[i], backup_ports[i]);
        } else {
            ss_log("REPL: Replicated delete for %s to %s:%d", filename, backup_ips[i], backup_ports[i]);
        }
        close(sock);
    }
}


static void* repl_worker_thread(void* arg) {
    while (true) {
        ReplQueueNode* node = repl_queue_pop(&g_repl_queue);
        if (node == NULL) {
            ss_log("REPL: Worker thread shutting down.");
            break; // Shutdown
        }
        
        if (node->operation == MSG_S2S_REPLICATE_FILE) {
            _do_replication_update(node->filename);
        } else if (node->operation == MSG_S2S_DELETE_FILE) {
            _do_replication_delete(node->filename);
        }
        
        free(node);
    }
    return NULL;
}

void repl_start_worker() {
    repl_queue_init(&g_repl_queue);
    if (pthread_create(&g_repl_thread, NULL, repl_worker_thread, NULL) != 0) {
        ss_log("FATAL: Could not create replication worker thread!");
        exit(1);
    }
}

void repl_schedule_update(const char* filename) {
    ss_log("REPL: Scheduling update for %s", filename);
    repl_queue_push(&g_repl_queue, filename, MSG_S2S_REPLICATE_FILE);
}

void repl_schedule_delete(const char* filename) {
    ss_log("REPL: Scheduling delete for %s", filename);
    repl_queue_push(&g_repl_queue, filename, MSG_S2S_DELETE_FILE);
}

void repl_shutdown_worker() {
    repl_queue_shutdown(&g_repl_queue);
    pthread_join(g_repl_thread, NULL);
    repl_queue_destroy(&g_repl_queue);
}

// --- Handle *INCOMING* Replication ---
// (This SS is a backup for another SS)

void handle_replication_receive(int sock) {
    MsgHeader header;
    if (recv_header(sock, &header) <= 0) {
        close(sock);
        return;
    }
    
    char filepath[MAX_PATH];

    if (header.type == MSG_S2S_REPLICATE_FILE) {
        if (header.payload_len != sizeof(Req_Replicate)) {
            ss_log("REPL_IN: Invalid replicate payload length %u (expected %zu)",
                   header.payload_len, sizeof(Req_Replicate));
            close(sock);
            return;
        }
        Req_Replicate req;
        if (recv_payload(sock, &req, sizeof(req)) <= 0) {
            close(sock);
            return;
        }
        snprintf(filepath, sizeof(filepath), "%s/%s", SS_FILES_DIR, req.filename);
        
        ss_log("REPL_IN: Receiving replica for %s (%llu bytes)", req.filename, (unsigned long long)req.file_size);
        
        // CRITICAL FIX: Acquire file lock before writing to prevent corruption
        // This prevents concurrent READ/CHECKPOINT/WRITE from accessing the file
        // while replication is overwriting it
        FileLock* lock = lock_map_get(&g_file_lock_map, req.filename);
        pthread_rwlock_wrlock(&lock->file_lock);
        ss_log("REPL_IN: Acquired write lock for %s", req.filename);
        
        FILE* f = fopen(filepath, "wb");
        if (!f) {
            perror("REPL_IN: Failed to open file for writing");
            pthread_rwlock_unlock(&lock->file_lock);
            close(sock);
            return;
        }

        char buffer[4096];
        uint64_t bytes_received = 0;
        while (bytes_received < req.file_size) {
            ssize_t to_read = (req.file_size - bytes_received > sizeof(buffer)) ? sizeof(buffer) : (req.file_size - bytes_received);
            ssize_t n = recv(sock, buffer, to_read, 0);
            if (n <= 0) break;
            fwrite(buffer, 1, n, f);
            bytes_received += n;
        }
        fclose(f);

        if (bytes_received != req.file_size) {
            ss_log("REPL_IN: Incomplete replica for %s (received %llu/%llu). Discarding partial file.",
                   req.filename,
                   (unsigned long long)bytes_received,
                   (unsigned long long)req.file_size);
            unlink(filepath);
            pthread_rwlock_unlock(&lock->file_lock);
            close(sock);
            return;
        }

        ss_log("REPL_IN: Finished receiving %s", req.filename);
        
        // FIX: Update metadata table with owner info from request
        // Mark as BACKUP file (is_backup=true)
        time_t now = time(NULL);
        FileMetadataNode* existing = metadata_table_get(g_metadata_table, req.filename);
        if (existing) {
            // Update existing metadata - MUST update owner too!
            metadata_table_insert(g_metadata_table, req.filename, req.owner,
                                req.file_size, 0, 0, now, now, true);
            free(existing);
            ss_log("REPL_IN: Updated metadata for %s (owner: %s, size: %llu, is_backup=true)", 
                   req.filename, req.owner, (unsigned long long)req.file_size);
        } else {
            // Insert new metadata with owner info from request - mark as backup
            metadata_table_insert(g_metadata_table, req.filename, req.owner,
                                req.file_size, 0, 0, now, now, true);
            ss_log("REPL_IN: Created metadata for %s (owner: %s, is_backup=true)", req.filename, req.owner);
        }
        
        // Release file lock after metadata update
        pthread_rwlock_unlock(&lock->file_lock);
        ss_log("REPL_IN: Released write lock for %s", req.filename);
        
    } else if (header.type == MSG_S2S_DELETE_FILE) {
        if (header.payload_len != sizeof(Req_FileOp)) {
            ss_log("REPL_IN: Invalid delete payload length %u (expected %zu)",
                   header.payload_len, sizeof(Req_FileOp));
            close(sock);
            return;
        }
        Req_FileOp req;
        if (recv_payload(sock, &req, sizeof(req)) <= 0) {
            close(sock);
            return;
        }
        snprintf(filepath, sizeof(filepath), "%s/%s", SS_FILES_DIR, req.filename);
        
        ss_log("REPL_IN: Receiving delete for %s", req.filename);
        
        // CRITICAL FIX: Acquire file lock before deleting to prevent corruption
        FileLock* lock = lock_map_get(&g_file_lock_map, req.filename);
        pthread_rwlock_wrlock(&lock->file_lock);
        ss_log("REPL_IN: Acquired write lock for delete %s", req.filename);
        
        if (unlink(filepath) != 0) {
            ss_log("REPL_IN: Failed to delete %s: %s", req.filename, strerror(errno));
        }
        
        // FIX: Also delete from metadata table
        metadata_table_remove(g_metadata_table, req.filename);
        ss_log("REPL_IN: Deleted metadata for %s", req.filename);
        
        // Release file lock after deletion
        pthread_rwlock_unlock(&lock->file_lock);
        ss_log("REPL_IN: Released write lock for %s", req.filename);
    }
    
    send_response(sock, MSG_S2S_ACK, NULL, 0); // Send ACK
    close(sock);
}
