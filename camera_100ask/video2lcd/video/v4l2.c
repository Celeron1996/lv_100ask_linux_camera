#include <config.h>
#include <video_manager.h>
#include <disp_manager.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <string.h>
#include <unistd.h>

// 定义V4L2驱动支持的像素格式数组
// 包含YUYV（YUV422）、MJPEG（MJPEG压缩格式）、RGB565（16位RGB）三种常用格式
static int g_aiSupportedFormats[] = {V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_RGB565};

// 函数声明：读写模式下获取/释放视频帧
static int V4l2GetFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);
static int V4l2PutFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);
// V4L2视频设备操作结构体实例
static T_VideoOpr g_tV4l2VideoOpr;

/**
 * @brief 检查当前像素格式是否在支持列表中
 * @param iPixelFormat 待检查的像素格式（V4L2定义的格式宏）
 * @return 1-支持，0-不支持
 */
static int isSupportThisFormat(int iPixelFormat)
{
    int i;
    // 遍历支持的格式数组，匹配则返回支持
    for (i = 0; i < sizeof(g_aiSupportedFormats)/sizeof(g_aiSupportedFormats[0]); i++)
    {
        if (g_aiSupportedFormats[i] == iPixelFormat)
            return 1;
    }
    return 0;
}

/* 参考 luvcview工具的实现逻辑 */

/* V4L2设备操作核心流程：
 * 1. 打开设备文件后，通过VIDIOC_QUERYCAP查询设备能力，确认是视频捕获设备、支持的IO模式（流模式/读写模式）
 * 2. VIDIOC_ENUM_FMT 枚举设备支持的所有像素格式
 * 3. VIDIOC_S_FMT    设置摄像头输出的像素格式、分辨率等参数
 * 4. VIDIOC_REQBUFS  向驱动申请视频缓冲区（内存）
 * 
 * 流模式（STREAMING）操作流程：
 * 5. VIDIOC_QUERYBUF 查询每个缓冲区的物理地址等信息，通过mmap映射到用户空间
 * 6. VIDIOC_QBUF     将空缓冲区入队，供驱动填充数据
 * 7. VIDIOC_STREAMON 启动视频流采集
 * 8. poll            阻塞等待缓冲区有数据（帧就绪）
 * 9. VIDIOC_DQBUF    从队列取出已填充数据的缓冲区（获取帧）
 * 10. 处理视频帧数据（解码/显示等）
 * 11. VIDIOC_QBUF     将处理完的缓冲区重新入队，循环采集
 * ...
 * 12. VIDIOC_STREAMOFF 停止视频流采集
 * 
 * 读写模式（READ/WRITE）操作流程：
 * 5. 直接通过read系统调用从设备读取帧数据
 * 6. 处理视频帧数据
 * 7. 循环read读取下一帧
 * ...
 * 8. 关闭设备停止采集
 */

/**
 * @brief 初始化V4L2视频设备（核心函数）
 * @param strDevName 设备节点名（如/dev/video0）
 * @param ptVideoDevice 视频设备结构体指针，保存初始化后的设备信息
 * @return 0-成功，-1-失败
 */
static int V4l2InitDevice(char *strDevName, PT_VideoDevice ptVideoDevice)
{
    int i;                  // 循环变量
    int iFd;                // 设备文件描述符
    int iError;             // ioctl调用返回值
    struct v4l2_capability tV4l2Cap;        // 设备能力描述结构体
	struct v4l2_fmtdesc tFmtDesc;           // 像素格式枚举结构体
    struct v4l2_format  tV4l2Fmt;           // 格式设置结构体
    struct v4l2_requestbuffers tV4l2ReqBuffs; // 缓冲区申请结构体
    struct v4l2_buffer tV4l2Buf;            // 单个缓冲区信息结构体

    int iLcdWidth;          // LCD屏宽度（用于匹配摄像头分辨率）
    int iLcdHeigt;          // LCD屏高度
    int iLcdBpp;            // LCD屏色深（bits per pixel）

    // 以读写模式打开视频设备节点
    iFd = open(strDevName, O_RDWR);
    if (iFd < 0)
    {
        DBG_PRINTF("can not open %s\n", strDevName);
        return -1;
    }
    // 保存文件描述符到设备结构体
    ptVideoDevice->iFd = iFd;

    // 清空设备能力结构体，避免脏数据
    memset(&tV4l2Cap, 0, sizeof(struct v4l2_capability));
    // 查询设备能力：VIDIOC_QUERYCAP是V4L2设备必须实现的ioctl
    iError = ioctl(iFd, VIDIOC_QUERYCAP, &tV4l2Cap);
    if (iError) {
    	DBG_PRINTF("Error opening device %s: unable to query device.\n", strDevName);
    	goto err_exit; // 出错跳转到资源释放逻辑
    }

    // 检查设备是否具备视频捕获能力（必须是视频采集设备）
    if (!(tV4l2Cap.capabilities & V4L2_CAP_VIDEO_CAPTURE))
    {
    	DBG_PRINTF("%s is not a video capture device\n", strDevName);
        goto err_exit;
    }

    // 检查并打印设备支持的IO模式：流模式（高效，推荐）
	if (tV4l2Cap.capabilities & V4L2_CAP_STREAMING) {
	    DBG_PRINTF("%s supports streaming i/o\n", strDevName);
	}
    // 检查并打印设备支持的IO模式：读写模式（简单，效率低）
	if (tV4l2Cap.capabilities & V4L2_CAP_READWRITE) {
	    DBG_PRINTF("%s supports read i/o\n", strDevName);
	}

    // 枚举设备支持的像素格式，找到我们支持的格式
	memset(&tFmtDesc, 0, sizeof(tFmtDesc));
	tFmtDesc.index = 0;                      // 格式索引，从0开始枚举
	tFmtDesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 类型为视频捕获
	while ((iError = ioctl(iFd, VIDIOC_ENUM_FMT, &tFmtDesc)) == 0) {
        // 检查当前枚举的格式是否在我们的支持列表中
        if (isSupportThisFormat(tFmtDesc.pixelformat))
        {
            // 匹配成功，保存该格式到设备结构体
            ptVideoDevice->iPixelFormat = tFmtDesc.pixelformat;
            break;
        }
		tFmtDesc.index++; // 枚举下一个格式
	}

    // 未找到支持的像素格式，初始化失败
    if (!ptVideoDevice->iPixelFormat)
    {
    	DBG_PRINTF("can not support the format of this device\n");
        goto err_exit;        
    }

    // 获取LCD显示分辨率，用于设置摄像头输出分辨率（匹配显示）
    GetDispResolution(&iLcdWidth, &iLcdHeigt, &iLcdBpp);
    // 清空格式设置结构体
    memset(&tV4l2Fmt, 0, sizeof(struct v4l2_format));
    tV4l2Fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
    tV4l2Fmt.fmt.pix.pixelformat = ptVideoDevice->iPixelFormat; // 设置匹配的像素格式
    tV4l2Fmt.fmt.pix.width       = iLcdWidth;    // 宽度匹配LCD
    tV4l2Fmt.fmt.pix.height      = iLcdHeigt;    // 高度匹配LCD
    tV4l2Fmt.fmt.pix.field       = V4L2_FIELD_ANY; // 不限制场模式（逐行/隔行）

    /* 如果应用程序设置的参数（如分辨率）超出设备支持范围，
     * 驱动会自动修改为最接近的支持值，并通过结构体返回实际设置
     */
    iError = ioctl(iFd, VIDIOC_S_FMT, &tV4l2Fmt); 
    if (iError) 
    {
    	DBG_PRINTF("Unable to set format\n");
        goto err_exit;        
    }
    // 保存驱动实际生效的分辨率（可能和请求值不同）
    ptVideoDevice->iWidth  = tV4l2Fmt.fmt.pix.width;
    ptVideoDevice->iHeight = tV4l2Fmt.fmt.pix.height;

    /* 向驱动申请视频缓冲区 */
    memset(&tV4l2ReqBuffs, 0, sizeof(struct v4l2_requestbuffers));
    tV4l2ReqBuffs.count = NB_BUFFER;                // 申请的缓冲区数量（宏定义）
    tV4l2ReqBuffs.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
    tV4l2ReqBuffs.memory = V4L2_MEMORY_MMAP;        // 缓冲区类型：内存映射

    // 执行缓冲区申请
    iError = ioctl(iFd, VIDIOC_REQBUFS, &tV4l2ReqBuffs);
    if (iError) 
    {
    	DBG_PRINTF("Unable to allocate buffers.\n");
        goto err_exit;        
    }
    
    // 保存实际申请到的缓冲区数量（可能和请求值不同）
    ptVideoDevice->iVideoBufCnt = tV4l2ReqBuffs.count;

    // 如果设备支持流模式（STREAMING），初始化映射缓冲区
    if (tV4l2Cap.capabilities & V4L2_CAP_STREAMING)
    {
        /* 映射每个缓冲区到用户空间 */
        for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++) 
        {
        	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
        	tV4l2Buf.index = i;                        // 缓冲区索引
        	tV4l2Buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
        	tV4l2Buf.memory = V4L2_MEMORY_MMAP;        // 内存映射类型
        	// 查询第i个缓冲区的详细信息（物理地址、大小等）
        	iError = ioctl(iFd, VIDIOC_QUERYBUF, &tV4l2Buf);
        	if (iError) 
            {
        	    DBG_PRINTF("Unable to query buffer.\n");
        	    goto err_exit;
        	}

            // 保存单个缓冲区的最大长度
            ptVideoDevice->iVideoBufMaxLen = tV4l2Buf.length;
        	// 将内核缓冲区映射到用户空间（0表示让系统自动分配虚拟地址）
        	ptVideoDevice->pucVideBuf[i] = mmap(0 /* start anywhere */ ,
        			  tV4l2Buf.length, PROT_READ, MAP_SHARED, iFd,
        			  tV4l2Buf.m.offset);
        	// 映射失败检查
        	if (ptVideoDevice->pucVideBuf[i] == MAP_FAILED) 
            {
        	    DBG_PRINTF("Unable to map buffer\n");
        	    goto err_exit;
        	}
        }        

        /* 将所有缓冲区入队，供驱动填充数据 */
        for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++) 
        {
        	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
        	tV4l2Buf.index = i;                        // 缓冲区索引
        	tV4l2Buf.type  = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
        	tV4l2Buf.memory = V4L2_MEMORY_MMAP;        // 内存映射类型
        	// 执行缓冲区入队
        	iError = ioctl(iFd, VIDIOC_QBUF, &tV4l2Buf);
        	if (iError)
            {
        	    DBG_PRINTF("Unable to queue buffer.\n");
        	    goto err_exit;
        	}
        }
        
    }
    // 如果设备仅支持读写模式（READ/WRITE），初始化读写缓冲区
    else if (tV4l2Cap.capabilities & V4L2_CAP_READWRITE)
    {
        // 替换操作函数为读写模式的实现
        g_tV4l2VideoOpr.GetFrame = V4l2GetFrameForReadWrite;
        g_tV4l2VideoOpr.PutFrame = V4l2PutFrameForReadWrite;
        
        // 读写模式下仅需1个缓冲区
        ptVideoDevice->iVideoBufCnt  = 1;
        /* 根据设备支持的格式，一帧数据最大按4字节/像素预留内存（兼容所有格式） */
        ptVideoDevice->iVideoBufMaxLen = ptVideoDevice->iWidth * ptVideoDevice->iHeight * 4;
        // 动态分配缓冲区内存
        ptVideoDevice->pucVideBuf[0] = malloc(ptVideoDevice->iVideoBufMaxLen);
    }

    // 关联设备操作结构体，供上层调用
    ptVideoDevice->ptOPr = &g_tV4l2VideoOpr;
    return 0;
    
// 出错退出：释放已申请的资源
err_exit:    
    close(iFd);
    return -1;    
}

/**
 * @brief 退出V4L2设备，释放所有资源
 * @param ptVideoDevice 视频设备结构体指针
 * @return 0-成功
 */
static int V4l2ExitDevice(PT_VideoDevice ptVideoDevice)
{
    int i;
    // 遍历释放所有映射/分配的缓冲区
    for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++)
    {
        if (ptVideoDevice->pucVideBuf[i])
        {
            // 如果是映射内存，执行解除映射；如果是动态分配，执行free
            if (ptVideoDevice->ptOPr->GetFrame == V4l2GetFrameForStreaming) {
                munmap(ptVideoDevice->pucVideBuf[i], ptVideoDevice->iVideoBufMaxLen);
            } else {
                free(ptVideoDevice->pucVideBuf[i]);
            }
            ptVideoDevice->pucVideBuf[i] = NULL;
        }
    }
    // 关闭设备文件描述符
    close(ptVideoDevice->iFd);
    return 0;
}
    
/**
 * @brief 流模式下获取一帧视频数据
 * @param ptVideoDevice 视频设备结构体指针
 * @param ptVideoBuf 输出参数：获取到的帧数据信息
 * @return 0-成功，-1-失败
 */
static int V4l2GetFrameForStreaming(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    struct pollfd tFds[1];   // poll监听结构体
    int iRet;                // 返回值
    struct v4l2_buffer tV4l2Buf; // 缓冲区信息结构体
            
    /* 步骤1：poll阻塞等待缓冲区有数据 */
    tFds[0].fd     = ptVideoDevice->iFd;  // 监听的文件描述符
    tFds[0].events = POLLIN;              // 监听读事件（缓冲区就绪）

    // 无限阻塞等待，直到有数据或出错
    iRet = poll(tFds, 1, -1);
    if (iRet <= 0)
    {
        DBG_PRINTF("poll error!\n");
        return -1;
    }
    
    /* 步骤2：取出就绪的缓冲区（DQBUF = Dequeue Buffer） */
    memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
    tV4l2Buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
    tV4l2Buf.memory = V4L2_MEMORY_MMAP;          // 内存映射类型
    // 执行缓冲区出队
    iRet = ioctl(ptVideoDevice->iFd, VIDIOC_DQBUF, &tV4l2Buf);
    if (iRet < 0) 
    {
    	DBG_PRINTF("Unable to dequeue buffer.\n");
    	return -1;
    }
    // 保存当前出队的缓冲区索引（用于后续重新入队）
    ptVideoDevice->iVideoBufCurIndex = tV4l2Buf.index;

    // 填充视频帧信息到输出结构体
    ptVideoBuf->iPixelFormat        = ptVideoDevice->iPixelFormat; // 像素格式
    ptVideoBuf->tPixelDatas.iWidth  = ptVideoDevice->iWidth;       // 宽度
    ptVideoBuf->tPixelDatas.iHeight = ptVideoDevice->iHeight;      // 高度
    // 根据像素格式设置色深：YUYV/RGB565为16位，MJPEG为压缩格式（色深0）
    ptVideoBuf->tPixelDatas.iBpp    = (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_YUYV) ? 16 : \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_MJPEG) ? 0 :  \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_RGB565) ? 16 :  \
                                        0;
    // 计算一行数据的字节数 = 宽度 * 色深 / 8
    ptVideoBuf->tPixelDatas.iLineBytes    = ptVideoDevice->iWidth * ptVideoBuf->tPixelDatas.iBpp / 8;
    // 实际有效数据长度（驱动填充的字节数）
    ptVideoBuf->tPixelDatas.iTotalBytes   = tV4l2Buf.bytesused;
    // 帧数据的用户空间地址
    ptVideoBuf->tPixelDatas.aucPixelDatas = ptVideoDevice->pucVideBuf[tV4l2Buf.index];    
    return 0;
}

/**
 * @brief 流模式下释放视频帧（将缓冲区重新入队）
 * @param ptVideoDevice 视频设备结构体指针
 * @param ptVideoBuf 已处理完的帧数据信息
 * @return 0-成功，-1-失败
 */
static int V4l2PutFrameForStreaming(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    struct v4l2_buffer tV4l2Buf; // 缓冲区信息结构体
    int iError;                  // ioctl返回值
    
    // 清空结构体，避免脏数据
	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
	tV4l2Buf.index  = ptVideoDevice->iVideoBufCurIndex; // 待入队的缓冲区索引
	tV4l2Buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;     // 视频捕获类型
	tV4l2Buf.memory = V4L2_MEMORY_MMAP;                 // 内存映射类型
	// 执行缓冲区重新入队，供驱动填充下一帧数据
	iError = ioctl(ptVideoDevice->iFd, VIDIOC_QBUF, &tV4l2Buf);
	if (iError) 
    {
	    DBG_PRINTF("Unable to queue buffer.\n");
	    return -1;
	}
    return 0;
}

/**
 * @brief 读写模式下获取一帧视频数据（直接read）
 * @param ptVideoDevice 视频设备结构体指针
 * @param ptVideoBuf 输出参数：获取到的帧数据信息
 * @return 0-成功，-1-失败
 */
static int V4l2GetFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    int iRet; // read返回值

    // 从设备文件读取一帧数据到缓冲区
    iRet = read(ptVideoDevice->iFd, ptVideoDevice->pucVideBuf[0], ptVideoDevice->iVideoBufMaxLen);
    if (iRet <= 0) // 读取失败或EOF
    {
        return -1;
    }
    
    // 填充视频帧信息（逻辑同流模式）
    ptVideoBuf->iPixelFormat        = ptVideoDevice->iPixelFormat;
    ptVideoBuf->tPixelDatas.iWidth  = ptVideoDevice->iWidth;
    ptVideoBuf->tPixelDatas.iHeight = ptVideoDevice->iHeight;
    ptVideoBuf->tPixelDatas.iBpp    = (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_YUYV) ? 16 : \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_MJPEG) ? 0 :  \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_RGB565)? 16 : \
                                          0;
    ptVideoBuf->tPixelDatas.iLineBytes    = ptVideoDevice->iWidth * ptVideoBuf->tPixelDatas.iBpp / 8;
    ptVideoBuf->tPixelDatas.iTotalBytes   = iRet; // 实际读取的字节数
    ptVideoBuf->tPixelDatas.aucPixelDatas = ptVideoDevice->pucVideBuf[0];    
    
    return 0;
}

/**
 * @brief 读写模式下释放视频帧（无需操作，仅占位）
 * @param ptVideoDevice 视频设备结构体指针
 * @param ptVideoBuf 已处理完的帧数据信息
 * @return 0-成功
 */
static int V4l2PutFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    // 读写模式下读取后缓冲区可直接覆盖，无需入队操作
    return 0;
}

/**
 * @brief 启动V4L2视频采集（流模式）
 * @param ptVideoDevice 视频设备结构体指针
 * @return 0-成功，-1-失败
 */
static int V4l2StartDevice(PT_VideoDevice ptVideoDevice)
{
    int iType = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
    int iError;                              // ioctl返回值

    // 启动视频流采集：VIDIOC_STREAMON
    iError = ioctl(ptVideoDevice->iFd, VIDIOC_STREAMON, &iType);
    if (iError) 
    {
    	DBG_PRINTF("Unable to start capture.\n");
    	return -1;
    }
    return 0;
}
    
/**
 * @brief 停止V4L2视频采集（流模式）
 * @param ptVideoDevice 视频设备结构体指针
 * @return 0-成功，-1-失败
 */
static int V4l2StopDevice(PT_VideoDevice ptVideoDevice)
{
    int iType = V4L2_BUF_TYPE_VIDEO_CAPTURE; // 视频捕获类型
    int iError;                              // ioctl返回值

    // 停止视频流采集：VIDIOC_STREAMOFF
    iError = ioctl(ptVideoDevice->iFd, VIDIOC_STREAMOFF, &iType);
    if (iError) 
    {
    	DBG_PRINTF("Unable to stop capture.\n");
    	return -1;
    }
    return 0;
}

/**
 * @brief 获取当前设备设置的像素格式
 * @param ptVideoDevice 视频设备结构体指针
 * @return 像素格式（V4L2定义的格式宏）
 */
static int V4l2GetFormat(PT_VideoDevice ptVideoDevice)
{
    return ptVideoDevice->iPixelFormat;
}

/* 构造V4L2视频设备操作结构体 */
static T_VideoOpr g_tV4l2VideoOpr = {
    .name        = "v4l2",                // 设备名称
    .InitDevice  = V4l2InitDevice,        // 初始化设备
    .ExitDevice  = V4l2ExitDevice,        // 退出设备
    .GetFormat   = V4l2GetFormat,         // 获取像素格式
    .GetFrame    = V4l2GetFrameForStreaming, // 流模式获取帧
    .PutFrame    = V4l2PutFrameForStreaming, // 流模式释放帧
    .StartDevice = V4l2StartDevice,       // 启动采集
    .StopDevice  = V4l2StopDevice         // 停止采集
};

/* 注册V4L2操作结构体到视频管理模块 */
int V4l2Init(void)
{
    // 将V4L2操作接口注册到全局视频设备列表
    return RegisterVideoOpr(&g_tV4l2VideoOpr);
}