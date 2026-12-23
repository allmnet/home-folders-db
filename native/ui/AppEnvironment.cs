using System.Runtime.InteropServices;
using System.Text;

namespace HomeCleanupUi;

// MSIX(스토어) 패키지로 실행 중인지 확인한다.
// 패키지 앱에서는 서비스 설치, HKCU 자동 시작, 외부 MCP 등록 같은 관리자/레지스트리 작업을 지원하지 않는다.
public static class AppEnvironment
{
    private const int ErrorInsufficientBuffer = 122; // 패키지 컨텍스트: 필요한 버퍼 길이를 돌려준다

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetCurrentPackageFullName(ref int packageFullNameLength, StringBuilder? packageFullName);

    public static bool IsPackaged
    {
        get
        {
            try
            {
                int len = 0;
                return GetCurrentPackageFullName(ref len, null) == ErrorInsufficientBuffer;
            }
            catch
            {
                return false;
            }
        }
    }
}
