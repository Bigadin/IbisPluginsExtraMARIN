#include "scenestreamer.h"

#include "cameraobject.h"
#include "ibisapi.h"
#include "polydataobject.h"
#include "sceneobject.h"
#include "trackedsceneobject.h"

#include <vtkCellArray.h>
#include <vtkMatrix4x4.h>
#include <vtkPoints.h>
#include <vtkPolyData.h>
#include <vtkTransform.h>
#include <vtkTriangleFilter.h>

#include "igtlMessageHeader.h"
#include "igtlOSUtil.h"
#include "igtlTimeStamp.h"
#include "igtlPolyDataMessage.h"
#include "igtlStringMessage.h"
#include "igtlTransformMessage.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <chrono>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <vector>

namespace
{
const char * kCameraNameInConfig = "iPad";  // same tool name as MARIN_CAMERA_NAME_IN_CONFIG
const int kIntrinsicsPeriodMs    = 2000;

/** FNV-1a 64, enough to tell two meshes apart (not a security hash). */
struct Fnv64
{
    unsigned long long h = 1469598103934665603ULL;
    void Add( const void * data, size_t n )
    {
        const unsigned char * p = static_cast<const unsigned char *>( data );
        for( size_t i = 0; i < n; ++i )
        {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    }
};

void CopyMatrix( vtkMatrix4x4 * m, double out[16] )
{
    for( int r = 0; r < 4; ++r )
        for( int c = 0; c < 4; ++c ) out[r * 4 + c] = m->GetElement( r, c );
}

/** Hidden when the object, or the tracked tool it hangs from, is not usable. */
bool IsShown( SceneObject * obj )
{
    if( obj->IsHidden() ) return false;
    for( SceneObject * p = obj; p; p = p->GetParent() )
    {
        TrackedSceneObject * tracked = TrackedSceneObject::SafeDownCast( p );
        if( tracked && tracked->GetState() != TrackerToolState::Ok ) return false;
    }
    return true;
}
}  // namespace

SceneStreamer::SceneStreamer() {}

SceneStreamer::~SceneStreamer() { Stop(); }

void SceneStreamer::Start( const std::string & host, int port )
{
    if( m_running ) return;
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_host = host;
        m_port = port;
    }
    m_running = true;
    m_thread  = std::thread( &SceneStreamer::ConnectionLoop, this );
}

void SceneStreamer::Stop()
{
    if( !m_running ) return;
    m_running = false;
    m_wake.notify_all();
    if( m_thread.joinable() ) m_thread.join();
}

std::string SceneStreamer::GetHost()
{
    std::lock_guard<std::mutex> lock( m_mutex );
    return m_host;
}

void SceneStreamer::SetHost( const std::string & host )
{
    std::lock_guard<std::mutex> lock( m_mutex );
    m_host = host;  // used from the next connection attempt
}

std::string SceneStreamer::GetStatusText()
{
    std::lock_guard<std::mutex> lock( m_mutex );
    std::ostringstream s;
    if( !m_running ) s << "Scene streaming: off";
    else if( m_connected )
        s << "Scene streaming: connected to " << m_host << ":" << m_port << ", " << m_objects.size() << " objects, "
          << ( m_meshBytesSent / ( 1024 * 1024 ) ) << " MB of meshes sent, "
          << ( m_haveCamera ? "camera " + m_cameraName : std::string( "NO camera in the scene" ) );
    else
        s << "Scene streaming: waiting for the tablet at " << m_host << ":" << m_port
          << ( m_lastError.empty() ? "" : " (" + m_lastError + ")" );
    return s.str();
}

//-------------------------------------------------------------------------------- GUI thread

std::string SceneStreamer::HashPolyData( vtkPolyData * pd )
{
    Fnv64 f;
    vtkPoints * points = pd->GetPoints();
    if( points )
    {
        const vtkIdType n = points->GetNumberOfPoints();
        f.Add( &n, sizeof( n ) );
        for( vtkIdType i = 0; i < n; ++i )
        {
            double p[3];
            points->GetPoint( i, p );
            float q[3] = { (float)p[0], (float)p[1], (float)p[2] };
            f.Add( q, sizeof( q ) );
        }
    }
    vtkCellArray * cells[2] = { pd->GetPolys(), pd->GetStrips() };
    for( vtkCellArray * c : cells )
    {
        if( !c ) continue;
        const vtkIdType n = c->GetNumberOfConnectivityIds();
        f.Add( &n, sizeof( n ) );
        vtkIdType npts;
        const vtkIdType * pts;
        for( c->InitTraversal(); c->GetNextCell( npts, pts ); )
        {
            f.Add( &npts, sizeof( npts ) );
            f.Add( pts, sizeof( vtkIdType ) * npts );
        }
    }
    char text[17];
    std::snprintf( text, sizeof( text ), "%016llx", f.h );
    return std::string( text );
}

std::string SceneStreamer::BuildObjectListJson( const std::map<int, ObjectState> & objects )
{
    QJsonArray list;
    for( const auto & kv : objects )
    {
        const ObjectState & o = kv.second;
        QJsonObject j;
        j["id"]      = o.id;
        j["name"]    = QString::fromStdString( o.name );
        j["mesh"]    = QString::fromStdString( o.meshHash );
        j["color"]   = QJsonArray{ o.color[0], o.color[1], o.color[2] };
        j["opacity"] = o.opacity;
        j["visible"] = o.visible;
        list.append( j );
    }
    QJsonObject root;
    root["version"] = 1;
    root["objects"] = list;
    return QJsonDocument( root ).toJson( QJsonDocument::Compact ).toStdString();
}

void SceneStreamer::Tick( IbisAPI * api )
{
    if( !m_running || !api ) return;

    // --- surfaces: every polydata object of the scene, including the tool models that the
    // tracker plugin hangs under the tracked tools ("3D Model"), so the tablet shows the same pointer.
    std::map<int, ObjectState> objects;
    std::map<int, PolyDataObject *> byId;
    for( SceneObject * obj : api->GetAllObjects() )
    {
        PolyDataObject * pdo = PolyDataObject::SafeDownCast( obj );
        if( !pdo ) continue;
        vtkPolyData * pd = pdo->GetPolyData();
        if( !pd || pd->GetNumberOfPoints() == 0 || ( pd->GetNumberOfPolys() + pd->GetNumberOfStrips() ) == 0 ) continue;

        ObjectState s;
        s.id   = pdo->GetObjectID();
        s.name = pdo->GetName().toStdString();
        MeshCache & cache = m_meshCache[s.id];
        if( cache.hash.empty() || cache.polyDataMTime != pd->GetMTime() )
        {
            cache.hash          = HashPolyData( pd );
            cache.polyDataMTime = pd->GetMTime();
        }
        s.meshHash = cache.hash;
        double * c = pdo->GetColor();
        s.color[0] = c[0];
        s.color[1] = c[1];
        s.color[2] = c[2];
        s.opacity  = pdo->GetOpacity();
        s.visible  = IsShown( pdo );
        CopyMatrix( pdo->GetWorldTransform()->GetMatrix(), s.world );
        objects[s.id] = s;
        byId[s.id]    = pdo;
    }
    std::string listJson = BuildObjectListJson( objects );

    // --- tracked camera: the one named like the tablet tool, otherwise the first camera
    QList<CameraObject *> cameras;
    api->GetAllCameraObjects( cameras );
    CameraObject * camera = nullptr;
    for( CameraObject * c : cameras )
        if( QString::compare( c->GetName(), kCameraNameInConfig, Qt::CaseInsensitive ) == 0 ) camera = c;
    if( !camera && !cameras.isEmpty() ) camera = cameras.first();

    double cameraPose[16];
    std::string intrinsics;
    if( camera )
    {
        // Optical centre = world transform x lens displacement (a translation along the camera Z),
        // as CameraObject builds m_opticalCenterTransform. The vtkCamera sits at its origin, looking
        // down -Z with +Y up.
        CopyMatrix( camera->GetWorldTransform()->GetMatrix(), cameraPose );
        const double d = camera->GetLensDisplacement();
        for( int r = 0; r < 3; ++r ) cameraPose[r * 4 + 3] += cameraPose[r * 4 + 2] * d;

        double fx, fy, cx, cyFromBottom;
        camera->GetFocalPix( fx, fy );
        camera->GetImageCenterPix( cx, cyFromBottom );
        const int w = camera->GetImageWidth(), h = camera->GetImageHeight();
        QJsonObject k;
        k["width"]  = w;
        k["height"] = h;
        k["fx"]     = fx;
        k["fy"]     = fy;
        k["cx"]     = cx;
        k["cy"]     = h - cyFromBottom;  // Ibis keeps the image centre from the bottom row
        k["k1"]     = camera->GetLensDistortion();
        intrinsics  = QJsonDocument( k ).toJson( QJsonDocument::Compact ).toStdString();
    }

    // --- meshes the tablet asked for: triangulated copies, made here because the scene objects
    // belong to the GUI thread; packing and sending happen in the send thread.
    std::set<int> requested;
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        requested.swap( m_requestedMeshes );
    }
    std::map<int, vtkSmartPointer<vtkPolyData>> copies;
    for( int id : requested )
    {
        auto it = byId.find( id );
        if( it == byId.end() ) continue;
        vtkSmartPointer<vtkTriangleFilter> tri = vtkSmartPointer<vtkTriangleFilter>::New();
        tri->SetInputData( it->second->GetPolyData() );
        tri->PassVertsOff();
        tri->PassLinesOff();
        tri->Update();
        vtkSmartPointer<vtkPolyData> copy = vtkSmartPointer<vtkPolyData>::New();
        copy->DeepCopy( tri->GetOutput() );
        copies[id] = copy;
    }

    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( listJson != m_objectListJson )
        {
            m_objectListJson = listJson;
            m_listDirty      = true;
        }
        m_objects    = objects;
        m_haveCamera = camera != nullptr;
        m_cameraName = camera ? camera->GetName().toStdString() : std::string();
        if( camera )
        {
            std::copy( cameraPose, cameraPose + 16, m_camera );
            m_intrinsicsJson = intrinsics;
        }
        for( auto & kv : copies ) m_meshesToSend[kv.first] = kv.second;
        m_posesDirty = true;
    }
    m_wake.notify_all();
}

//-------------------------------------------------------------------------------- send thread

namespace
{
// OpenIGTLink leaves the header timestamp at 0 unless it is set: the tablet uses it to measure latency.
void StampNow( igtl::MessageBase * msg )
{
    igtl::TimeStamp::Pointer ts = igtl::TimeStamp::New();
    ts->GetTime();
    msg->SetTimeStamp( ts );
}
}  // namespace

void SceneStreamer::ConnectionLoop()
{
    while( m_running )
    {
        std::string host;
        int port;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            host = m_host;
            port = m_port;
        }

        igtl::ClientSocket::Pointer socket = igtl::ClientSocket::New();
        if( host.empty() || socket->ConnectToServer( host.c_str(), port, false ) != 0 )
        {
            {
                std::lock_guard<std::mutex> lock( m_mutex );
                m_lastError = "no answer";
            }
            for( int i = 0; i < 10 && m_running; ++i ) igtl::Sleep( 100 );
            continue;
        }

        std::cout << "[OpenIGTLSender] Scene streaming connected to " << host << ":" << port << std::endl;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_listDirty = true;  // a new tablet knows nothing yet
            m_meshesToSend.clear();
            m_requestedMeshes.clear();
            m_lastError.clear();
        }
        m_connected = true;
        std::thread receiver( &SceneStreamer::ReceiveLoop, this, socket );

        auto lastIntrinsics = std::chrono::steady_clock::now() - std::chrono::hours( 1 );
        bool ok             = true;
        while( m_running && ok && m_connected )
        {
            std::string list, intrinsics;
            std::map<int, ObjectState> objects;
            std::map<int, vtkSmartPointer<vtkPolyData>> meshes;
            bool sendList = false, sendPoses = false, haveCamera = false;
            double cameraPose[16];
            {
                std::unique_lock<std::mutex> lock( m_mutex );
                m_wake.wait_for( lock, std::chrono::milliseconds( 100 ),
                                 [this] { return !m_running || m_posesDirty || m_listDirty || !m_meshesToSend.empty(); } );
                sendList  = m_listDirty;
                sendPoses = m_posesDirty;
                list      = m_objectListJson;
                objects   = m_objects;
                // One mesh per pass so the poses keep flowing between two large meshes.
                if( !m_meshesToSend.empty() )
                {
                    meshes.insert( *m_meshesToSend.begin() );
                    m_meshesToSend.erase( m_meshesToSend.begin() );
                }
                haveCamera = m_haveCamera;
                std::copy( m_camera, m_camera + 16, cameraPose );
                intrinsics   = m_intrinsicsJson;
                m_listDirty  = false;
                m_posesDirty = false;
            }

            if( sendList && !list.empty() ) ok = ok && SendString( socket, "SceneObjects", list );
            if( sendPoses )
            {
                for( const auto & kv : objects )
                {
                    if( !ok ) break;
                    if( !kv.second.visible ) continue;
                    char device[21];
                    std::snprintf( device, sizeof( device ), "Obj%d", kv.first );
                    ok = SendTransform( socket, device, kv.second.world );
                }
                if( ok && haveCamera ) ok = SendTransform( socket, "Camera", cameraPose );
            }
            auto now = std::chrono::steady_clock::now();
            if( ok && haveCamera && !intrinsics.empty() &&
                std::chrono::duration_cast<std::chrono::milliseconds>( now - lastIntrinsics ).count() >= kIntrinsicsPeriodMs )
            {
                ok             = SendString( socket, "CameraIntrinsics", intrinsics );
                lastIntrinsics = now;
            }
            for( auto & kv : meshes )
                if( ok ) ok = SendMesh( socket, kv.first, kv.second );
        }

        m_connected = false;
        socket->CloseSocket();  // also unblocks the receiver
        if( receiver.joinable() ) receiver.join();
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_lastError = "connection lost";
        }
        std::cout << "[OpenIGTLSender] Scene streaming disconnected." << std::endl;
    }
}

void SceneStreamer::ReceiveLoop( igtl::ClientSocket::Pointer socket )
{
    while( m_running && m_connected )
    {
        igtl::MessageHeader::Pointer header = igtl::MessageHeader::New();
        header->InitBuffer();
        bool timeout = false;
        igtlUint64 r = socket->Receive( header->GetBufferPointer(), header->GetBufferSize(), timeout );
        if( r != header->GetBufferSize() ) break;
        header->Unpack();

        if( std::string( header->GetDeviceType() ) == "STRING" )
        {
            igtl::StringMessage::Pointer msg = igtl::StringMessage::New();
            msg->SetMessageHeader( header );
            msg->AllocateBuffer();
            r = socket->Receive( msg->GetBufferBodyPointer(), msg->GetBufferBodySize(), timeout );
            if( r != msg->GetBufferBodySize() ) break;
            if( msg->Unpack( 1 ) & igtl::MessageHeader::UNPACK_BODY )
                HandleString( msg->GetDeviceName(), msg->GetString() );
        }
        else
        {
            socket->Skip( header->GetBodySizeToRead(), 0 );
        }
    }
    m_connected = false;
    m_wake.notify_all();
}

void SceneStreamer::HandleString( const std::string & device, const std::string & text )
{
    if( device != "GetMeshes" ) return;
    QJsonDocument doc = QJsonDocument::fromJson( QByteArray::fromStdString( text ) );
    QJsonArray ids    = doc.object().value( "ids" ).toArray();
    std::lock_guard<std::mutex> lock( m_mutex );
    for( const QJsonValue & v : ids ) m_requestedMeshes.insert( v.toInt() );
}

bool SceneStreamer::SendAll( igtl::ClientSocket::Pointer socket, const void * data, size_t size )
{
    std::lock_guard<std::mutex> lock( m_socketMutex );
    return socket->Send( data, size ) == 1;
}

bool SceneStreamer::SendString( igtl::ClientSocket::Pointer socket, const char * device, const std::string & text )
{
    igtl::StringMessage::Pointer msg = igtl::StringMessage::New();
    msg->SetHeaderVersion( IGTL_HEADER_VERSION_1 );
    msg->SetDeviceName( device );
    msg->SetEncoding( 106 );  // UTF-8
    msg->SetString( text.c_str() );
    StampNow( msg );
    msg->Pack();
    return SendAll( socket, msg->GetBufferPointer(), msg->GetBufferSize() );
}

bool SceneStreamer::SendTransform( igtl::ClientSocket::Pointer socket, const char * device, const double m[16] )
{
    igtl::TransformMessage::Pointer msg = igtl::TransformMessage::New();
    msg->SetHeaderVersion( IGTL_HEADER_VERSION_1 );
    msg->SetDeviceName( device );
    igtl::Matrix4x4 matrix;
    for( int r = 0; r < 4; ++r )
        for( int c = 0; c < 4; ++c ) matrix[r][c] = (float)m[r * 4 + c];
    msg->SetMatrix( matrix );
    StampNow( msg );
    msg->Pack();
    return SendAll( socket, msg->GetBufferPointer(), msg->GetBufferSize() );
}

bool SceneStreamer::SendMesh( igtl::ClientSocket::Pointer socket, int id, vtkPolyData * mesh )
{
    igtl::PolyDataPointArray::Pointer points = igtl::PolyDataPointArray::New();
    const vtkIdType n                        = mesh->GetNumberOfPoints();
    points->SetNumberOfPoints( (int)n );
    for( vtkIdType i = 0; i < n; ++i )
    {
        double p[3];
        mesh->GetPoint( i, p );
        points->SetPoint( (unsigned int)i, (igtlFloat32)p[0], (igtlFloat32)p[1], (igtlFloat32)p[2] );
    }

    igtl::PolyDataCellArray::Pointer polygons = igtl::PolyDataCellArray::New();
    vtkCellArray * polys                      = mesh->GetPolys();
    std::vector<igtlUint32> cell;
    vtkIdType npts;
    const vtkIdType * pts;
    for( polys->InitTraversal(); polys->GetNextCell( npts, pts ); )
    {
        cell.resize( npts );
        for( vtkIdType i = 0; i < npts; ++i ) cell[i] = (igtlUint32)pts[i];
        polygons->AddCell( (int)npts, cell.data() );
    }

    igtl::PolyDataMessage::Pointer msg = igtl::PolyDataMessage::New();
    msg->SetHeaderVersion( IGTL_HEADER_VERSION_1 );
    char device[21];
    std::snprintf( device, sizeof( device ), "Mesh%d", id );
    msg->SetDeviceName( device );
    msg->SetPoints( points );
    msg->SetPolygons( polygons );
    StampNow( msg );
    msg->Pack();
    bool ok = SendAll( socket, msg->GetBufferPointer(), msg->GetBufferSize() );
    if( ok )
    {
        m_meshBytesSent += (long long)msg->GetBufferSize();
        std::cout << "[OpenIGTLSender] Sent mesh " << id << ": " << n << " points, " << polygons->GetNumberOfCells()
                  << " triangles, " << ( msg->GetBufferSize() / 1024 ) << " KB" << std::endl;
    }
    return ok;
}
