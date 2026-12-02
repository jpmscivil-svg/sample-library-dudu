// L0b: the product identifier - one "identify" request per file to a leased scan worker (N01 §3/§5.3).
//  * the worker opens the file beneath its root by handles, once, deny-write (Windows), and computes the content hash,
//    PcmId and exact facts from that one handle; it reports identity/size/LastWrite/ChangeTime before and after;
//  * the result is BOUND to this request: the worker must echo the same root identity and relative path, and the
//    scanner then checks identity, size and LastWrite against its own listing (Scanner.h);
//  * a crash, limit breach, stall or protocol violation retires the worker (a fresh one is spawned for the next
//    item) and returns Quarantined; the scanner records the quarantine key (N01 §3).
#pragma once
#include "Scanner.h"
#include "worker/WorkerHost.h"

namespace sld::scan
{
class WorkerIdentifier : public Identifier
{
public:
    explicit WorkerIdentifier (worker::WorkerPool& pool, int leaseWaitMs = 120000, int callTimeoutMs = 0)
        : pool_ (pool), waitMs_ (leaseWaitMs), timeoutMs_ (callTimeoutMs) {}
    IdentifyResult identify (const IdentifyRequest& req) override;
private:
    worker::WorkerPool& pool_;
    int waitMs_, timeoutMs_;
};
} // namespace sld::scan
