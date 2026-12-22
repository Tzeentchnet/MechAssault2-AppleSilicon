extern "C" const char *xbox_log_path(const char *path,char *out,size_t size);
// 1.2.4 (stall-124): the harness screenshot (RECOMP_PC_UI_DUMP, test tools only; players never set it) is copied
// out of the staging texture here, on the GPU thread, and written to disk by a helper thread. Up to 1.2.3 the
// fopen/fwrite/fclose of the 5 MB BMP ran inside the host present, so a disk that stopped completing writes
// (12-04: about 40 s) stopped the GPU thread, the game thread's fence wait with it, and every frame. When the
// previous shot is still being written the next one is skipped, never waited for. If the copy or the thread
// cannot be made, that shot is skipped. File names, numbering, the log line and the cadence are unchanged;
// the log line can now come a little after lines that follow it.
struct CaptureJob{char path[MAX_PATH];UINT width,height;uint32_t *pixels;};
static std::atomic<DWORD> capture_busy_since{0};   // GetTickCount()|1 while a shot is being written, 0 when idle
static unsigned capture_skipped;
extern "C" unsigned long ma2_capture_busy_ms(void)
{
    DWORD since=capture_busy_since.load();
    return since?(unsigned long)(GetTickCount()-since)|1ul:0ul;
}
static DWORD WINAPI capture_writer(LPVOID parameter)
{
    CaptureJob *job=(CaptureJob *)parameter;
    FILE *file=fopen(job->path,"wb");
    if(file) {
        BITMAPFILEHEADER header={0};BITMAPINFOHEADER info={0};
        header.bfType=0x4D42;header.bfOffBits=sizeof(header)+sizeof(info);
        header.bfSize=header.bfOffBits+job->width*job->height*4;
        info.biSize=sizeof(info);info.biWidth=job->width;info.biHeight=-(LONG)job->height;
        info.biPlanes=1;info.biBitCount=32;info.biCompression=BI_RGB;
        fwrite(&header,1,sizeof(header),file);fwrite(&info,1,sizeof(info),file);
        fwrite(job->pixels,4,(size_t)job->width*job->height,file);
        fclose(file);
        {char shown[MAX_PATH*2];fprintf(stderr,"[PC-MENU] captured native settings: %s\n",xbox_log_path(job->path,shown,sizeof shown));}
    }
    free(job->pixels);free(job);
    capture_busy_since.store(0);
    return 0;
}
static void capture_panel(ID3D11Device *device,ID3D11DeviceContext *context)
{
    static bool captured;
    static DWORD captured_at;
    static unsigned capture_index;
    const char *path=getenv("RECOMP_PC_UI_DUMP");
    unsigned interval=(unsigned)env_int("RECOMP_PC_UI_DUMP_INTERVAL_MS",0);
    bool always=env_int("RECOMP_PC_UI_DUMP_ALWAYS",0)!=0;
    if(!path || (!opened && !always) || (!always && GetTickCount()-opened_at<200) ||
       (captured && (!interval || GetTickCount()-captured_at<interval)))return;
    if(capture_busy_since.load()) {   // the last shot is still being written: skip this one, never wait
        captured=true;captured_at=GetTickCount();
        if(!(capture_skipped++%8))fprintf(stderr,"[PC-MENU] capture skipped, the last one is still being written (%u skipped)\n",capture_skipped);
        return;
    }
    ID3D11RenderTargetView *view=nullptr;ID3D11Resource *resource=nullptr;
    ID3D11Texture2D *image=nullptr,*staging=nullptr;
    context->OMGetRenderTargets(1,&view,nullptr);if(!view)return;
    view->GetResource(&resource);view->Release();
    resource->QueryInterface(__uuidof(ID3D11Texture2D),(void **)&image);resource->Release();
    if(!image)return;
    D3D11_TEXTURE2D_DESC desc;image->GetDesc(&desc);
    desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.MiscFlags=0;
    if(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&staging))) {
        context->CopyResource(staging,image);D3D11_MAPPED_SUBRESOURCE mapped;
        if(SUCCEEDED(context->Map(staging,0,D3D11_MAP_READ,0,&mapped))) {
            CaptureJob *job=(CaptureJob *)calloc(1,sizeof *job);
            uint32_t *pixels=job?(uint32_t *)malloc((size_t)desc.Width*desc.Height*4):nullptr;
            if(job && pixels) {
                for(UINT y=0;y<desc.Height;y++)
                    memcpy(pixels+(size_t)y*desc.Width,(char *)mapped.pData+(size_t)y*mapped.RowPitch,(size_t)desc.Width*4);
                job->width=desc.Width;job->height=desc.Height;job->pixels=pixels;
                if(interval)snprintf(job->path,sizeof job->path,"%s-%04u.bmp",path,capture_index++);
                else snprintf(job->path,sizeof job->path,"%s",path);
            }
            context->Unmap(staging,0);   // before any file I/O
            if(job && pixels) {
                capture_busy_since.store(GetTickCount()|1u);
                HANDLE thread=CreateThread(nullptr,0,capture_writer,job,0,nullptr);
                if(thread)CloseHandle(thread);
                else {free(pixels);free(job);capture_busy_since.store(0);}   // no thread: no shot this time
            } else {free(pixels);free(job);}
            captured=true;captured_at=GetTickCount();
        }
        staging->Release();
    }
    image->Release();
}
