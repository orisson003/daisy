// System.Net.Http.WebRequestHandler: .NET Framework's HttpClientHandler with the HttpWebRequest knobs on it (in
// System.Net.Http.WebRequest.dll, which .NET 8 does not have). Programs made it their HTTP handler (Greenshot's
// update check through Dapplo.HttpExtensions stopped at its constructor). Here it is HttpClientHandler itself; the
// certificate callback is carried onto the handler's own, and the knobs .NET 8's handler has no counterpart for
// (pipelining, read/write timeout, cache policy, impersonation) are kept as values and change nothing, which is what
// .NET 8's SocketsHttpHandler does with them too.
using System.Net.Cache;
using System.Net.Security;
using System.Security.Principal;

namespace System.Net.Http
{
    public class WebRequestHandler : HttpClientHandler
    {
        RemoteCertificateValidationCallback serverCertificateValidationCallback;

        public bool AllowPipelining { get; set; } = true;
        public AuthenticationLevel AuthenticationLevel { get; set; } = AuthenticationLevel.MutualAuthRequested;
        public RequestCachePolicy CachePolicy { get; set; }
        public TimeSpan ContinueTimeout { get; set; } = TimeSpan.FromMilliseconds(350);
        public TokenImpersonationLevel ImpersonationLevel { get; set; } = TokenImpersonationLevel.Delegation;
        public int ReadWriteTimeout { get; set; } = 300000;
        public bool UnsafeAuthenticatedConnectionSharing { get; set; }

        public RemoteCertificateValidationCallback ServerCertificateValidationCallback
        {
            get => serverCertificateValidationCallback;
            set
            {
                serverCertificateValidationCallback = value;
                // the Framework passed the request object as the sender; .NET 8's callback gets the request message
                ServerCertificateCustomValidationCallback = value == null ? null
                    : (msg, cert, chain, errors) => value(msg, cert, chain, errors);
            }
        }
    }
}
