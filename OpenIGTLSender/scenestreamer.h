#ifndef SceneStreamer_h
#define SceneStreamer_h

// Scene streaming for the Unity tablet app (branch local-render / scene-streaming of
// Yanis---Tablet-code-ARSpine). Instead of rendering the 3D view in Ibis and sending it as video,
// Ibis sends its scene once and then only poses, and the tablet renders it at its own frame rate.
//
// Protocol (OpenIGTLink v1 headers, TCP, Ibis connects to the tablet on SCENE_PORT):
//   STRING   "SceneObjects"     JSON list of the surfaces to show, sent on connection and whenever
//                               it changes: {"version":1,"objects":[{"id","name","mesh","color":[r,g,b],
//                               "opacity","visible"}]}. "mesh" identifies the geometry (hash): the
//                               tablet keeps meshes it has already received, keyed by it.
//   POLYDATA "Mesh<id>"         geometry of object <id>, in its own coordinates (mm), triangles only,
//                               sent only when the tablet asks for it.
//   TRANSFORM "Obj<id>"         world transform of object <id> (object coordinates -> world, mm), every
//                               tick, for visible objects.
//   TRANSFORM "Camera"          optical centre of the tracked camera -> world, VTK camera convention
//                               (looks down -Z, +Y up): world transform x lens displacement.
//   STRING   "CameraIntrinsics" {"width","height","fx","fy","cx","cy","k1"}, pixels, cy from the top.
// Tablet -> Ibis, same connection:
//   STRING   "GetMeshes"        {"ids":[...]} meshes the tablet does not have.
// The axial / sagittal panels keep travelling as JPEG on UDP stream 1, unchanged.

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <vtkSmartPointer.h>

#include "igtlClientSocket.h"

class IbisAPI;
class vtkPolyData;

#define SCENE_PORT 18944

class SceneStreamer
{
public:
    SceneStreamer();
    ~SceneStreamer();

    /** Starts the connection thread (reconnects by itself). host = tablet address. */
    void Start( const std::string & host, int port = SCENE_PORT );
    void Stop();
    bool IsRunning() const { return m_running; }
    bool IsConnected() const { return m_connected; }
    std::string GetHost();
    void SetHost( const std::string & host );

    /** GUI thread, every Ibis clock tick: reads the scene and hands a snapshot to the send thread. */
    void Tick( IbisAPI * api );

    /** One line for the plugin panel. */
    std::string GetStatusText();

private:
    struct ObjectState
    {
        int id = -1;
        std::string name;
        std::string meshHash;
        double color[3] = { 1, 1, 1 };
        double opacity  = 1;
        bool visible    = true;
        double world[16];
    };

    struct MeshCache
    {
        unsigned long polyDataMTime = 0;
        std::string hash;
    };

    void ConnectionLoop();
    void ReceiveLoop( igtl::ClientSocket::Pointer socket );
    bool SendAll( igtl::ClientSocket::Pointer socket, const void * data, size_t size );
    bool SendString( igtl::ClientSocket::Pointer socket, const char * device, const std::string & text );
    bool SendTransform( igtl::ClientSocket::Pointer socket, const char * device, const double m[16] );
    bool SendMesh( igtl::ClientSocket::Pointer socket, int id, vtkPolyData * mesh );
    void HandleString( const std::string & device, const std::string & text );

    static std::string HashPolyData( vtkPolyData * pd );
    static std::string BuildObjectListJson( const std::map<int, ObjectState> & objects );

    // --- shared between the GUI thread and the send thread (m_mutex)
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::string m_host;
    int m_port = SCENE_PORT;
    std::map<int, ObjectState> m_objects;       // latest snapshot
    std::string m_objectListJson;               // latest list
    bool m_listDirty = true;                    // list changed or new connection
    bool m_haveCamera = false;
    double m_camera[16];
    std::string m_intrinsicsJson;
    std::string m_cameraName;
    bool m_posesDirty = false;
    std::set<int> m_requestedMeshes;            // asked by the tablet, not yet copied
    std::map<int, vtkSmartPointer<vtkPolyData>> m_meshesToSend;  // copied on the GUI thread
    std::string m_lastError;

    // --- GUI thread only
    std::map<int, MeshCache> m_meshCache;

    // --- threads
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_connected{ false };
    std::atomic<long long> m_meshBytesSent{ 0 };
    std::thread m_thread;
    std::mutex m_socketMutex;                   // one writer at a time on the socket
};

#endif
