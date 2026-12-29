// SPDX-License-Identifier: LGPL-2.1-or-later
namespace nocode
{
static bool identity( const nexus::GameConfiguration &config, UINT64 xuid, UINT32 claimed, nexus::NoCodeSave &save )
{
    const auto *model = config.game.child( "AdvancedUserModel" );
    const auto *id = config.game.child( "Identity" );
    return xuid && claimed == 0x29b50d6c && config.titleId == claimed && config.storeId == "BTC8BR7V276X" &&
           config.msaAppIdSource == nexus::MsaAppIdSource::Explicit && config.msaAppId == "00000000442669EF" &&
           !config.packageFamilyName.empty() && id && id->attribute( "Name" ) == "79ACB67D.BioShockInfinite" &&
           id->attribute( "Publisher" ) == "CN=DCA2C1C6-290F-4B45-B364-4233D2BFB9C8" && model && model->text == "false" &&
           nexus::GetNoCodeSave( config, save ) == S_OK && save.relative == "2K\\BioShock Infinite" &&
           !_stricmp( save.scid.c_str(), "48A00100-576A-4648-8221-E81929B50D6C" );
}
static HRESULT destination( const nexus::NoCodeSave &save, std::string &out )
{
    PWSTR saved = nullptr;
    auto hr = SHGetKnownFolderPath( FOLDERID_SavedGames, KF_FLAG_DEFAULT, nullptr, &saved );
    if ( FAILED( hr ) ) return hr;
    char base[FILES_PATH];
    int n = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, saved, -1, base, sizeof base, nullptr, nullptr );
    CoTaskMemFree( saved );
    if ( n < 4 || _strnicmp( base, "C:\\", 3 ) ) return E_ACCESSDENIED;
    out = std::string( base ) + "\\" + save.relative;
    return S_OK;
}
struct Handles
{
    std::vector<HANDLE> handles;
    Handles() = default;
    Handles( const Handles & ) = delete;
    ~Handles() { for ( auto h : handles ) CloseHandle( h ); }
    HANDLE open( const std::string &path, bool directory )
    {
        WCHAR wide[FILES_PATH];
        if ( FAILED( files_wide( path.c_str(), wide ) ) ) return INVALID_HANDLE_VALUE;
        // Wine may expose a Unix directory link only on a name lookup,
        // not on the handle returned by FILE_FLAG_OPEN_REPARSE_POINT.
        auto attrs = GetFileAttributesW( wide );
        if ( attrs == INVALID_FILE_ATTRIBUTES ) return INVALID_HANDLE_VALUE;
        if ( attrs & FILE_ATTRIBUTE_REPARSE_POINT || !!( attrs & FILE_ATTRIBUTE_DIRECTORY ) != directory )
        { SetLastError( ERROR_ACCESS_DENIED ); return INVALID_HANDLE_VALUE; }
        handles.push_back( INVALID_HANDLE_VALUE );
        auto h = CreateFileW( wide, FILE_READ_ATTRIBUTES,
                              directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr );
        if ( h == INVALID_HANDLE_VALUE ) { handles.pop_back(); return h; }
        handles.back() = h;
        if ( GetFileAttributesW( wide ) & FILE_ATTRIBUTE_REPARSE_POINT )
        { SetLastError( ERROR_ACCESS_DENIED ); return INVALID_HANDLE_VALUE; }
        return h;
    }
    HANDLE regular( const std::string &path )
    {
        // A Unix symlink to a regular file can be invisible to Win32's
        // attribute query. Do not read the initial name-based handle. Wine
        // resolves file IDs beneath the directory via AT_SYMLINK_NOFOLLOW.
        // Require the same direct child name and file ID before reading.
        if ( handles.empty() ) return INVALID_HANDLE_VALUE;
        HANDLE parent = handles.back();
        auto meta = open( path, false );
        BY_HANDLE_FILE_INFORMATION initial{}, actual{};
        if ( meta == INVALID_HANDLE_VALUE || !GetFileInformationByHandle( meta, &initial ) || initial.nNumberOfLinks != 1 )
            return INVALID_HANDLE_VALUE;
        FILE_ID_DESCRIPTOR id{};
        id.dwSize = sizeof id;
        id.Type = FileIdType;
        id.FileId.HighPart = initial.nFileIndexHigh;
        id.FileId.LowPart = initial.nFileIndexLow;
        handles.push_back( INVALID_HANDLE_VALUE );
        auto h = OpenFileById( parent, &id, GENERIC_READ, FILE_SHARE_READ, nullptr, 0 );
        if ( h == INVALID_HANDLE_VALUE ) { handles.pop_back(); return h; }
        handles.back() = h;
        WCHAR logical[FILES_PATH], resolved[FILES_PATH];
        auto a = GetFinalPathNameByHandleW( meta, logical, FILES_PATH, 0 );
        auto b = GetFinalPathNameByHandleW( h, resolved, FILES_PATH, 0 );
        if ( !a || a >= FILES_PATH || a != b || wcscmp( logical, resolved ) ||
             !GetFileInformationByHandle( h, &actual ) || actual.dwVolumeSerialNumber != initial.dwVolumeSerialNumber ||
             actual.nFileIndexHigh != initial.nFileIndexHigh || actual.nFileIndexLow != initial.nFileIndexLow )
            return INVALID_HANDLE_VALUE;
        return h;
    }
    bool still_named( const std::string &parent, const std::string &file, const BY_HANDLE_FILE_INFORMATION &initial )
    {
        Handles current;
        if ( current.pin( parent ) != S_OK ) return false;
        auto h = current.regular( file );
        BY_HANDLE_FILE_INFORMATION info{};
        return h != INVALID_HANDLE_VALUE && GetFileInformationByHandle( h, &info ) && info.nNumberOfLinks == 1 &&
               initial.dwVolumeSerialNumber == info.dwVolumeSerialNumber && initial.nFileIndexHigh == info.nFileIndexHigh &&
               initial.nFileIndexLow == info.nFileIndexLow && initial.nFileSizeLow == info.nFileSizeLow &&
               !info.nFileSizeHigh && CompareFileTime( &initial.ftLastWriteTime, &info.ftLastWriteTime ) == 0;
    }
    HRESULT pin( const std::string &path, bool create = false )
    {
        if ( path.size() < 4 || _strnicmp( path.c_str(), "C:\\", 3 ) ) return E_ACCESSDENIED;
        for ( size_t pos = 3; ; )
        {
            size_t end = path.find( '\\', pos );
            if ( !nexus::NoCodeComponent( std::string_view( path ).substr( pos, end - pos ) ) ) return E_ACCESSDENIED;
            const auto part = path.substr( 0, end );
            auto h = open( part, true );
            if ( h == INVALID_HANDLE_VALUE )
            {
                auto error = GetLastError();
                if ( error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND ) return E_ACCESSDENIED;
                if ( !create ) return S_FALSE;
                WCHAR wide[FILES_PATH];
                if ( FAILED( files_wide( part.c_str(), wide ) ) || !CreateDirectoryW( wide, nullptr ) ) return E_ACCESSDENIED;
                h = open( part, true );
            }
            BY_HANDLE_FILE_INFORMATION info{};
            if ( h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle( h, &info ) ||
                 ( info.dwFileAttributes & ( FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT ) ) != FILE_ATTRIBUTE_DIRECTORY )
                return E_ACCESSDENIED;
            if ( end == path.npos ) return S_OK;
            pos = end + 1;
        }
    }
};
using Image = std::map<std::string,std::string>;
struct Scan
{
    Handles pins;
    Image files;
    UINT64 total = 0;
    static HRESULT visit( const char *root, const char *container, const char *name, const WIN32_FIND_DATAW *entry,
                          void *arg ) noexcept
    try
    {
        auto &self = *static_cast<Scan *>( arg );
        if ( !nexus::NoCodeComponent( name ) || self.files.size() >= 4096 ) return E_GS_INVALID_CONTAINER_NAME;
        std::string dir = container;
        for ( auto &c : dir ) if ( c == '/' ) c = '\\';
        const std::string parent = std::string( root ) + "\\" + dir;
        if ( self.pins.pin( parent ) != S_OK ) return E_ACCESSDENIED;
        const auto path = parent + "\\" + name;
        auto h = self.pins.regular( path );
        BY_HANDLE_FILE_INFORMATION info{};
        if ( h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle( h, &info ) || GetFileType( h ) != FILE_TYPE_DISK ||
             info.dwFileAttributes & ( FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT ) || info.nNumberOfLinks != 1 ||
             info.nFileSizeHigh || info.nFileSizeLow != entry->nFileSizeLow || info.nFileSizeLow > FILES_MAX_BLOB ||
             ( self.total += info.nFileSizeLow ) > SAVE_QUOTA ) return E_ACCESSDENIED;
        std::string bytes( info.nFileSizeLow, 0 );
        DWORD read = 0;
        if ( !self.pins.still_named( parent, path, info ) ||
             !ReadFile( h, bytes.data(), info.nFileSizeLow, &read, nullptr ) || read != info.nFileSizeLow ||
             !self.pins.still_named( parent, path, info ) ||
             !self.files.emplace( dir + "\\" + name, std::move( bytes ) ).second ) return E_FAIL;
        return S_OK;
    }
    catch ( ... ) { return E_OUTOFMEMORY; }
    HRESULT read( const std::string &path )
    {
        auto hr = pins.pin( path );
        return hr == S_OK ? files_walk( path.c_str(), "", visit, this ) : hr;
    }
};

// Validate every remote name and reject case aliases before exporting even
// into a fresh private view. No object corresponding to a root file exists.
struct Inventory
{
    Image revisions;
    std::vector<std::wstring> keys;
    HRESULT hr = S_OK;
    static BOOL check( XGameSaveProvider *p, const char *container, void *arg ) noexcept
    {
        auto &self = *static_cast<Inventory *>( arg );
        container_state state{};
        auto &hr = self.hr;
        try
        {
            hr = load_state( p, container, &state );
            if ( SUCCEEDED( hr ) ) hr = files_validate_download( &state );
            if ( SUCCEEDED( hr ) && ( !state.count || state.dirty ) ) hr = E_GS_CONTAINER_NOT_IN_SYNC;
            for ( UINT32 i = 0; SUCCEEDED( hr ) && i < state.count; ++i )
            {
                WCHAR wide[FILES_PATH];
                std::string key = std::string( container ) + '/' + state.blobs[i].name;
                if ( !nexus::NoCodeComponent( state.blobs[i].name ) || FAILED( files_wide( key.c_str(), wide ) ) ||
                     self.keys.size() >= 4096 ) { hr = E_GS_INVALID_CONTAINER_NAME; break; }
                for ( auto &other : self.keys ) if ( CompareStringOrdinal( wide, -1, other.c_str(), -1, TRUE ) == CSTR_EQUAL )
                    hr = E_GS_INVALID_CONTAINER_NAME;
                self.keys.emplace_back( wide );
                for ( auto &c : key ) if ( c == '/' ) c = '\\';
                if ( !state.remote[0] || !self.revisions.emplace( key, state.remote ).second ) hr = E_FAIL;
            }
        }
        catch ( ... ) { hr = E_OUTOFMEMORY; }
        free_state( &state );
        return SUCCEEDED( hr );
    }
};

struct Intent
{
    std::string folder = "C:\\NexusSaveSession", path = folder + "\\pending", saved, scope, baseline;
    static std::string digest( const std::string &bytes )
    {
        BCRYPT_ALG_HANDLE alg{};
        std::string hash( 32, 0 );
        if ( bytes.size() > MAXDWORD || BCryptOpenAlgorithmProvider( &alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0 ) ) throw E_FAIL;
        auto status = BCryptHash( alg, nullptr, 0, (BYTE *)bytes.data(), bytes.size(), (BYTE *)hash.data(), 32 );
        BCryptCloseAlgorithmProvider( alg, 0 );
        if ( status ) throw E_FAIL;
        return hash;
    }
    static std::string image( const Image &files )
    {
        std::string entries;
        for ( auto &[name, value] : files ) entries += digest( name ) + digest( value );
        return digest( entries );
    }
    std::string record( const std::string &local ) const
    {
        auto data = scope + baseline + local;
        return data + digest( data );
    }
    bool load( std::string &out ) const
    {
        Handles pin;
        WCHAR wide[FILES_PATH];
        if ( pin.pin( folder ) != S_OK || FAILED( files_wide( path.c_str(), wide ) ) ) return false;
        if ( GetFileAttributesW( wide ) == INVALID_FILE_ATTRIBUTES ) return GetLastError() == ERROR_FILE_NOT_FOUND;
        auto file = pin.regular( path );
        BY_HANDLE_FILE_INFORMATION info{};
        if ( file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle( file, &info ) || info.nFileSizeHigh ||
             ( info.nFileSizeLow != 128 && info.nFileSizeLow != 4 ) ) return false;
        out.resize( info.nFileSizeLow );
        DWORD n{};
        if ( !ReadFile( file, out.data(), out.size(), &n, nullptr ) || n != out.size() || !pin.still_named( folder, path, info ) ) return false;
        return out == "idle" || ( out.size() == 128 && digest( out.substr( 0, 96 ) ) == out.substr( 96 ) );
    }
    bool store( const std::string &next )
    {
        Handles pin;
        std::string current;
        if ( pin.pin( folder ) != S_OK || !load( current ) || current != saved ) return false;
        if ( next != saved && files_write( path.c_str(), (const BYTE *)next.data(), next.size() ) != S_OK ) return false;
        saved = next;
        return true;
    }
};
struct Package
{
    std::string alias, target, token;
    Intent intent;
    Handles pins;
    BY_HANDLE_FILE_INFORMATION root{};
    UINT64 user = 0;
    bool bound( bool first = false )
    {
        Handles current;
        auto &keep = first ? pins : current;
        BY_HANDLE_FILE_INFORMATION info{};
        for ( auto &path : { alias, target } )
        {
            if ( keep.pin( path ) != S_OK || !GetFileInformationByHandle( keep.handles.back(), &info ) ) return false;
            if ( first && path == alias ) root = info;
            if ( info.dwVolumeSerialNumber != root.dwVolumeSerialNumber || info.nFileIndexLow != root.nFileIndexLow ||
                 info.nFileIndexHigh != root.nFileIndexHigh ) return false;
        }
        return _stricmp( alias.c_str(), target.c_str() ) != 0;
    }
    bool valid( XGameSaveProvider *p ) const
    {
        return p && p->files && p->no_code && p->locked && p->session_lock && p->cloud && p->xuid &&
               p->scid && !_stricmp( p->scid, "48a00100-576a-4648-8221-e81929b50d6c" ) &&
               !save_sync_disabled() && sync_mode() == SYNC_AUTO;
    }
    static HRESULT empty_view( const std::string &alias )
    {
        WCHAR pattern[FILES_PATH];
        if ( FAILED( files_wide( ( alias + "\\*" ).c_str(), pattern ) ) ) return E_INVALIDARG;
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW( pattern, &data );
        if ( find == INVALID_HANDLE_VALUE ) return E_ACCESSDENIED;
        do {
            if ( wcscmp( data.cFileName, L"." ) && wcscmp( data.cFileName, L".." ) )
            { FindClose( find ); return E_ACCESSDENIED; }
        } while ( FindNextFileW( find, &data ) );
        DWORD error = GetLastError();
        FindClose( find );
        return error == ERROR_NO_MORE_FILES ? S_OK : E_FAIL;
    }
    HRESULT prepare( XGameSaveProvider *p )
    {
        if ( user || !valid( p ) || !bound( true ) || !intent.load( intent.saved ) ) return E_ACCESSDENIED;
        intent.scope = Intent::digest( "nocode-v2:29b50d6c:" + std::to_string( p->xuid ) + ":" + p->scid + ":" + token );
        const bool retry = !intent.saved.empty();
        if ( retry && ( intent.saved.size() != 128 || intent.saved.substr( 0, 32 ) != intent.scope ||
                        intent.saved.substr( 64, 32 ) == std::string( 32, 0 ) ) ) return E_GS_CONTAINER_NOT_IN_SYNC;
        // Never export over a previous session. Compare a separate download
        // against the old revisions and the exact captured local bytes first.
        const std::string incoming = retry ? std::string( p->root ) + ".incoming-view" : alias;
        WCHAR wide[FILES_PATH];
        if ( retry && ( FAILED( files_wide( incoming.c_str(), wide ) ) || !CreateDirectoryW( wide, nullptr ) ) ) return E_ACCESSDENIED;
        if ( empty_view( incoming ) != S_OK ) return E_ACCESSDENIED;
        HRESULT hr = cloud_sync( p );
        if ( hr != S_OK ) return hr;
        Inventory inventory;
        if ( ( hr = enumerate_local( p, Inventory::check, &inventory ) ) != S_OK ) return hr;
        if ( inventory.hr != S_OK || !bound() ) return E_ACCESSDENIED;
        files_cache_context view{ incoming.c_str(), S_OK, FALSE };
        if ( ( hr = enumerate_local( p, files_cache_visit, &view ) ) != S_OK ) return hr;
        if ( view.hr != S_OK ) return view.hr;
        Scan restored;
        if ( restored.read( incoming ) != S_OK || restored.files.size() != inventory.keys.size() ) return E_GS_CONTAINER_NOT_IN_SYNC;
        // The working cache and game view can both change on exit. Keep an
        // independent, verified pre-play copy. Retries already have one in
        // their separate incoming view. Never replace a previous backup.
        if ( !retry && !restored.files.empty() )
        {
            const auto before = std::string( p->root ) + ".before";
            if ( FAILED( files_wide( before.c_str(), wide ) ) || !CreateDirectoryW( wide, nullptr ) ) return E_ACCESSDENIED;
            files_cache_context copy{ before.c_str(), S_OK, FALSE };
            Scan verified;
            if ( enumerate_local( p, files_cache_visit, &copy ) != S_OK || copy.hr != S_OK ||
                 verified.read( before ) != S_OK || verified.files != restored.files ) return E_GS_CONTAINER_NOT_IN_SYNC;
        }
        intent.baseline = Intent::digest( Intent::image( inventory.revisions ) + Intent::image( restored.files ) );
        if ( retry )
        {
            Scan prior;
            if ( prior.read( alias ) != S_OK || Intent::image( prior.files ) != intent.saved.substr( 64, 32 ) )
                return E_GS_CONTAINER_NOT_IN_SYNC;
            // A changed cloud revision is safe only when the complete upload
            // already arrived. Then the ordinary importer has nothing to send.
            if ( intent.baseline != intent.saved.substr( 32, 32 ) && prior.files != restored.files )
                return E_GS_CONTAINER_NOT_IN_SYNC;
        }
        if ( files_renew( p ) != S_OK || !bound() ) return E_GS_CONTAINER_NOT_IN_SYNC;
        SaveStatus( "nexus-files: package prepared retry=%u downloaded=%u files=%u\n",
                    unsigned( retry ), p->downloaded, unsigned( restored.files.size() ) );
        user = p->xuid;
        return S_OK;
    }
    HRESULT finish( XGameSaveProvider *p )
    {
        if ( !p || !user || user != p->xuid || !bound() ) return E_ACCESSDENIED;
        user = 0;
        Scan local;
        if ( local.read( alias ) != S_OK ) return E_ACCESSDENIED;
        if ( !intent.store( intent.record( Intent::image( local.files ) ) ) ) return E_FAIL;
        if ( !valid( p ) ) return E_GS_CONTAINER_NOT_IN_SYNC;
        // Import a captured image only. No path is reopened in the game view
        // for its bytes, and missing local names never imply cloud deletions.
        std::string stage = std::string( p->root ) + ".out";
        WCHAR wide[FILES_PATH];
        if ( FAILED( files_wide( stage.c_str(), wide ) ) || !CreateDirectoryW( wide, nullptr ) ) return E_ACCESSDENIED;
        HRESULT hr;
        for ( const auto &[key, bytes] : local.files )
        {
            auto path = stage + "\\" + key;
            if ( FAILED( hr = files_mkdir( path.substr( 0, path.rfind( '\\' ) ).c_str() ) ) ||
                 FAILED( hr = files_write( path.c_str(), reinterpret_cast<const BYTE *>( bytes.data() ), bytes.size() ) ) ) return hr;
        }
        files_import_context scan{p,0};
        if ( ( hr = files_walk( stage.c_str(), "", files_import_one, &scan ) ) != S_OK ) return hr;
        Scan confirmed;
        if ( confirmed.read( alias ) != S_OK || confirmed.files != local.files || !bound() || files_renew( p ) != S_OK )
            return E_GS_CONTAINER_NOT_IN_SYNC;
        HRESULT uploaded = S_OK;
        hr = enumerate_local( p, files_upload_visit, &uploaded );
        if ( hr != S_OK || uploaded != S_OK ) return hr != S_OK ? hr : uploaded;
        return intent.store( "idle" ) ? S_OK : E_FAIL;
    }

    HRESULT play( XGameSaveProvider *p, const WCHAR *exe, WCHAR *command )
    {
        if ( !valid( p ) || user != p->xuid || !bound() ) return E_ACCESSDENIED;
        STARTUPINFOW startup{ sizeof( startup ) };
        PROCESS_INFORMATION game{};
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        HANDLE job = CreateJobObjectW( nullptr, nullptr );
        if ( !job ) return E_FAIL;
        if ( !SetInformationJobObject( job, JobObjectExtendedLimitInformation, &limits, sizeof limits ) ||
             !CreateProcessW( exe, command, nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &game ) )
        { CloseHandle( job ); return E_FAIL; }
        HRESULT hr = S_OK;
        // Arm a new view once. On retry, revalidate but do not replace the
        // confirmed digest until a clean exit gives us another snapshot.
        // If a failed child changed the bytes, prepare rejects them next time.
        bool armed = false;
        try
        {
            armed = AssignProcessToJobObject( job, game.hProcess ) &&
                    intent.store( intent.saved.empty() ? intent.record( std::string( 32, 0 ) ) : intent.saved );
        }
        catch ( ... ) { armed = false; }
        if ( !armed || ResumeThread( game.hThread ) == DWORD(-1) )
        { TerminateProcess( game.hProcess, 1 ); hr = E_ABORT; }
        CloseHandle( game.hThread );
        ULONGLONG renewed = GetTickCount64();
        bool exited = false;
        while ( hr == S_OK )
        {
            if ( !exited )
            {
                DWORD wait = WaitForSingleObject( game.hProcess, 30000 );
                if ( wait == WAIT_FAILED ) { hr = E_FAIL; break; }
                exited = wait == WAIT_OBJECT_0;
            }
            if ( exited )
            {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION active{};
                if ( !QueryInformationJobObject( job, JobObjectBasicAccountingInformation, &active, sizeof active, nullptr ) )
                { hr = E_FAIL; break; }
                if ( !active.ActiveProcesses ) break;
                Sleep( 250 );
            }
            if ( GetTickCount64() - renewed >= 30000 )
            {
                // A cloud failure must not terminate an ongoing game. Keep
                // the private view for recovery and refuse the final upload.
                if ( p->locked ) files_renew( p );
                renewed = GetTickCount64();
            }
        }
        DWORD code;
        if ( !GetExitCodeProcess( game.hProcess, &code ) || code ) hr = E_ABORT;
        CloseHandle( game.hProcess );
        CloseHandle( job );
        return hr == S_OK ? finish( p ) : hr;
    }
};

static HRESULT launch( const char *token )
{
    char session[34]{};
    if ( !token || strlen( token ) != 32 || strspn( token, "0123456789abcdef" ) != 32 ||
         GetEnvironmentVariableA( "NEXUS_SAVE_SESSION", session, sizeof session ) != 32 || strcmp( token, session ) ||
         save_sync_disabled() || sync_mode() != SYNC_AUTO ) return E_ACCESSDENIED;
    std::vector<WCHAR> cmd( 32768 );
    DWORD len = GetEnvironmentVariableW( L"NEXUS_SAVE_COMMAND", cmd.data(), cmd.size() );
    if ( !len || len >= cmd.size() ) return E_INVALIDARG;
    SetEnvironmentVariableW( L"NEXUS_SAVE_COMMAND", nullptr );
    SetEnvironmentVariableW( L"NEXUS_SAVE_SESSION", nullptr );
    int count = 0;
    auto argv = CommandLineToArgvW( cmd.data(), &count );
    if ( !argv ) return E_INVALIDARG;
    std::wstring exe = count ? argv[0] : L"";
    LocalFree( argv );
    constexpr WCHAR suffix[] = L"\\Binaries\\WinGDK\\XGame.exe";
    if ( exe.size() <= wcslen( suffix ) || _wcsnicmp( exe.c_str(), L"Z:\\", 3 ) ||
         _wcsicmp( exe.c_str() + exe.size() - wcslen( suffix ), suffix ) ) return E_INVALIDARG;
    std::wstring manifest = exe.substr( 0, exe.size() - wcslen( suffix ) ) + L"\\MicrosoftGame.config";
    char path[FILES_PATH];
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, manifest.c_str(), -1, path, sizeof path, nullptr, nullptr ) ) return E_INVALIDARG;
    INITIALIZE_OPTIONS options{};
    options.gameConfig = path;
    if ( nexus::InitializeGameConfiguration( &options ) != S_OK ) return E_INVALIDARG;
    auto config = nexus::GetGameConfiguration();
    if ( !config || config->configSource != nexus::GameConfigSource::File || config->titleId != 0x29b50d6c ) return E_ACCESSDENIED;
    auto list = config->game.child( "ExecutableList" );
    if ( !list || list->children.size() != 1 || !list->child( "Executable" ) ||
         list->child( "Executable" )->attribute( "Name" ) != "Binaries\\WinGDK\\XGame.exe" ) return E_ACCESSDENIED;
    auto release = []( XGameSaveProvider *p ) { p->session_lock = FALSE; close_provider( p ); };
    std::unique_ptr<XGameSaveProvider, decltype(release)> owner( static_cast<XGameSaveProvider *>( calloc( 1, sizeof(XGameSaveProvider) ) ), release );
    auto p = owner.get();
    if ( !p ) return E_OUTOFMEMORY;
    InitializeCriticalSection( &p->cs );
    IXThreadingImpl *threads = nullptr;
    // This dedicated monitor is not the title. Only the game should start
    // presence on XUserAddResult. Restore its bridge before process creation.
    char port[8]{};
    DWORD portLength = GetEnvironmentVariableA( "NEXUS_INVITE_PORT", port, sizeof port );
    if ( portLength >= sizeof port || ( portLength && !SetEnvironmentVariableA( "NEXUS_INVITE_PORT", nullptr ) ) ) return E_FAIL;
    HRESULT hr = files_sign_in( &threads, &p->user );
    if ( threads ) threads->Release();
    if ( portLength && !SetEnvironmentVariableA( "NEXUS_INVITE_PORT", port ) ) return E_FAIL;
    if ( hr != S_OK || !p->user || p->user->offline ) return E_ACCESSDENIED;
    p->xuid = xuser_get_xuid( p->user );
    nexus::NoCodeSave save;
    char scid[129];
    if ( !identity( *config, p->xuid, p->user->titleTokenTitleId, save ) ||
         files_normalize_scid( save.scid.c_str(), scid ) != S_OK ) return E_ACCESSDENIED;
    Package package;
    package.token = token;
    package.alias = "C:\\NexusSaveSession\\view";
    if ( destination( save, package.target ) != S_OK ) return E_ACCESSDENIED;
    p->files = p->no_code = TRUE;
    p->quota = SAVE_QUOTA;
    if ( !( p->scid = strdup( scid ) ) ) return E_OUTOFMEMORY;
    GUID id{};
    WCHAR name[40];
    if ( FAILED( CoCreateGuid( &id ) ) || !StringFromGUID2( id, name, 40 ) ) return E_FAIL;
    snprintf( p->root, sizeof p->root, "C:\\NexusSaveSession\\%I64u-%s-%ls", p->xuid, scid, name );
    WCHAR cache[FILES_PATH];
    if ( FAILED( files_wide( p->root, cache ) ) || !CreateDirectoryW( cache, nullptr ) ) return E_ACCESSDENIED;
    if ( ( hr = files_connect( p, p->xuid ) ) != S_OK || ( hr = package.prepare( p ) ) != S_OK ) return hr;
    hr = package.play( p, exe.c_str(), cmd.data() );
    p->session_lock = FALSE;
    HRESULT released = cloud_unlock( p, FALSE );
    if ( hr == S_OK ) hr = released;
    SaveStatus( "nexus-files: final-sync hr=%08lx uploaded=%u\n", hr, p->uploaded );
    return hr;
}
}

extern "C" void WINAPI XodusLaunchSavePackage( HWND, HINSTANCE, char *command, int )
{
    HRESULT hr = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    if ( SUCCEEDED( hr ) )
    {
        try { hr = nocode::launch( command ); } catch ( ... ) { hr = E_FAIL; }
        CoUninitialize();
    }
    SaveStatus( "nexus-files: package completion hr=%#lx\n", hr );
    ExitProcess( hr == S_OK ? 0 : 1 );
}
