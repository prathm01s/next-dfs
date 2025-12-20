# Next-DFS: Distributed File System

Next-DFS is a robust, distributed file system implemented in C, designed for high availability, scalability, and fault tolerance. It follows a classic Name Server (NS) and Storage Server (SS) architecture, supporting multiple concurrent clients with features like replication, recovery, load balancing, and fine-grained access control.

## Architecture

The system consists of three main components:

### 1. Name Server (NS)
The central coordinator of the file system. It manages:
-   **Metadata Management:** Stores file mappings (filename -> SS ID) and directory structures.
-   **Access Control:** Manages user permissions and authentication.
-   **Storage Server Management:** Handles SS registration, heartbeats, and failure detection.
-   **Load Balancing:** Distributes new files across available Storage Servers.

**Key Data Structures:**
-   **File Map Hash Table:** A custom O(1) nested hash table using double hashing (FNV-1a and djb2) to map `(owner, filename)` to Storage Server IDs. It uses fine-grained bucket locking for concurrency.
-   **Access Table:** A hash table storing user permissions (`rwo` - read, write, owner) for files.
-   **User Session Tree:** A tree structure representing the folder hierarchy for each logged-in user.

### 2. Storage Server (SS)
The data nodes that store the actual file content. They handle:
-   **File Operations:** Reading, writing, and streaming file data.
-   **Replication:** Asynchronously replicating files to a backup SS.
-   **Recovery:** Synchronizing data from a backup SS upon reconnection.
-   **Checkpoints:** Managing file versions for undo/revert functionality.

**Key Data Structures:**
-   **Thread-Safe Nested Metadata Table:** A two-level hash table (1024 outer buckets -> 64 inner buckets) storing file metadata (size, timestamps). It uses one mutex per outer bucket to ensure thread safety without global locking.
-   **Replication Queue:** A task queue managed by a dedicated worker thread to handle asynchronous replication with retries.

### 3. Client
A command-line interface that interacts with the system.
-   **Workflow:** Connects to the NS to authenticate and resolve file locations. For data operations (Read/Write), the client receives the SS IP/Port from the NS and connects directly to the SS to transfer data.

---

## Key Features

-   **O(1) Hashing:** Implemented using nested hash tables with double hashing (FNV-1a + djb2) to minimize collisions and ensure constant-time lookups.
-   **Concurrency Model:**
    -   **NS:** Uses a thread-per-client and thread-per-SS model.
    -   **SS:** Uses a thread-per-connection model for handling client requests.
    -   **Locking:** Fine-grained mutexes (bucket locks) are used in hash tables to maximize parallelism.
-   **Load Balancing:** The NS uses a Round-Robin strategy, selecting the Storage Server with the fewest files for new file creation.
-   **Replication:** Files are automatically replicated to a backup Storage Server (arranged in a circular topology). A dedicated worker thread handles replication tasks asynchronously.
-   **Recovery:** When a crashed SS rejoins, it automatically initiates a recovery process, pulling missing or updated files from its backup SS.
-   **Checkpoints (User):** Users can create named checkpoints (snapshots) of files and revert to them later.
-   **Persistence (System):** Metadata is automatically saved to disk every 60 seconds to ensure durability across restarts.
-   **Task Queues:** Used in the SS for managing replication tasks with retry logic (up to 5 attempts).
-   **Access Control:** Role-based permissions (Read, Write, Owner) enforced by the NS.

---

## Client Commands & Workflows

### Authentication
-   **LOGIN <username>**
    -   *Workflow:* Sends credentials to NS. NS validates against the user list. On success, a session is created.

### File Management (NS Operations)
-   **CREATE <filename>**
    -   *Workflow:* Client -> NS. NS selects an SS (Load Balancing), updates metadata, and instructs the SS to create an empty file.
-   **DELETE <filename>**
    -   *Workflow:* Client -> NS. NS verifies permissions, removes metadata, and instructs the Primary and Backup SS to delete the file.
-   **INFO <filename>**
    -   *Workflow:* Client -> NS. NS retrieves file metadata (size, owner, location) and returns it.
-   **VIEW [-l|-a]**
    -   *Workflow:* Client -> NS. NS lists all files accessible to the user (owned + granted access). Supports long listing (`-l`) and all files (`-a`).

### Data Operations (Direct SS Interaction)
-   **READ <filename>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS (Request Read). SS streams file content in chunks.
-   **WRITE <filename> <sentence_num>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS (Start Transaction). Client sends words/sentences. SS locks the file/sentence. Client sends `ETIRW` to commit.
-   **STREAM <filename>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS. SS streams the file word-by-word (simulating audio streaming).
-   **UNDO <filename>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS. SS reverts the file to the previous state (if available).

### Folder Operations
-   **CREATEFOLDER <name>**
    -   *Workflow:* Client -> NS. NS updates the user's directory tree structure.
-   **DELETEFOLDER <name>**
    -   *Workflow:* Client -> NS. NS removes the folder from the tree.
-   **OPEN <name> [-c]**
    -   *Workflow:* Client -> NS. NS changes the current working directory. `-c` creates the folder if it doesn't exist.
-   **OPENPARENT**
    -   *Workflow:* Client -> NS. Moves up one level in the directory tree.

### Access Control
-   **ADDACCESS -R|-W <filename> <username>**
    -   *Workflow:* Client -> NS. NS updates the Access Table to grant Read (-R) or Write (-W) permission to the target user.
-   **REMACCESS <filename> <username>**
    -   *Workflow:* Client -> NS. NS revokes permissions for the user.
-   **REQACCESS <filename>**
    -   *Workflow:* Client -> NS. Logs a request for access to a file owned by another user.
-   **VIEWREQ**
    -   *Workflow:* Client -> NS. Lists pending access requests for files owned by the current user.

### Advanced Features
-   **EXEC <filename>**
    -   *Workflow:* Client -> NS. NS identifies the SS. NS -> SS. SS executes the file (if executable) and returns the output.
-   **CHECKPOINT <filename> <tag>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS. SS creates a snapshot of the file with the given tag.
-   **REVERT <filename> <tag>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS. SS restores the file content from the tagged checkpoint.
-   **LISTCHECKPOINTS <filename>**
    -   *Workflow:* Client -> NS (Get SS IP). Client -> SS. SS lists all available checkpoints for the file.
