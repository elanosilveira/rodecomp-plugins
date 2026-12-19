// No driver calls, allocations or logging from the debug layer callback.
struct ValidationMessage {
  D3D12_MESSAGE_SEVERITY severity;
  int id;
  unsigned count;
  char text[1024];
};
struct ValidationHistory {
  ValidationMessage messages[256];
  unsigned used, dropped;
};
ValidationHistory validation = {};
SRWLOCK validationLock = SRWLOCK_INIT;
// The pinned SDK predates ID3D12InfoQueue1. Query its published COM ABI at runtime.
// DirectX-Headers/include/directx/d3d12sdklayers.h, ID3D12InfoQueue1.
using ValidationCallback = void (CALLBACK*)(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY, D3D12_MESSAGE_ID, LPCSTR, void*);
struct __declspec(uuid("2852dd88-b484-4c0c-b6b1-67168500e600")) ValidationQueue : ID3D12InfoQueue {
  virtual HRESULT STDMETHODCALLTYPE RegisterMessageCallback(ValidationCallback, UINT, void*, DWORD*) = 0;
  virtual HRESULT STDMETHODCALLTYPE UnregisterMessageCallback(DWORD) = 0;
};
Microsoft::WRL::ComPtr<ValidationQueue> subscribed;
DWORD cookie;
bool listening = false;

void CALLBACK OnMessage(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                        LPCSTR description, void*) {
  if (!description) return;
  AcquireSRWLockExclusive(&validationLock);
  unsigned slot = validation.used;
  for (unsigned i = 0; i < validation.used; ++i) {
    auto& m = validation.messages[i];
    if (m.id == int(id) && severity == m.severity && !strncmp(m.text, description, sizeof(m.text) - 1)) {
      ++m.count;
      ReleaseSRWLockExclusive(&validationLock);
      return;
    }
    if (validation.used == std::size(validation.messages) && m.severity > severity &&
        (slot == validation.used || m.severity > validation.messages[slot].severity)) slot = i;
  }
  if (validation.used < std::size(validation.messages)) ++validation.used;
  else ++validation.dropped;
  if (slot < validation.used) {
    auto& m = validation.messages[slot];
    m.severity = severity;
    m.id = int(id);
    m.count = 1;
    strncpy_s(m.text, description, _TRUNCATE);
  }
  ReleaseSRWLockExclusive(&validationLock);
}

void Drain(ID3D12InfoQueue* queue) {
  std::vector<unsigned char> bytes;
  const auto total = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
  for (UINT64 i = 0; i < total; ++i) {
    SIZE_T size = 0;
    if (FAILED(queue->GetMessage(i, nullptr, &size)) || !size || size > 65536) continue;
    bytes.resize(size);
    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
    if (SUCCEEDED(queue->GetMessage(i, msg, &size)))
      OnMessage(msg->Category, msg->Severity, msg->ID, msg->pDescription, nullptr);
  }
}

void StartValidation(ID3D12Device* device) {
  AcquireSRWLockExclusive(&validationLock);
  validation.used = validation.dropped = 0;
  ReleaseSRWLockExclusive(&validationLock);
  g_state.infoQueueHadError = false;
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&subscribed)))) {
    Drain(subscribed.Get());
    subscribed->ClearStoredMessages();
    listening = SUCCEEDED(subscribed->RegisterMessageCallback(OnMessage, 0, nullptr, &cookie));
  }
}

void StopValidation() {
  if (listening) subscribed->UnregisterMessageCallback(cookie);
  subscribed.Reset();
  listening = false;
}

void WriteValidation(Writer& w) {
  auto snapshot = std::make_unique<ValidationHistory>();
  if (!TryAcquireSRWLockShared(&validationLock)) { w.Line("Validation busy"); return; }
  *snapshot = validation;
  ReleaseSRWLockShared(&validationLock);
  w.Printf("Validation history: %u distinct, %u dropped/evicted\r\n", snapshot->used, snapshot->dropped);
  for (int level = 0; level <= D3D12_MESSAGE_SEVERITY_MESSAGE; ++level) {
    for (unsigned i = 0; i < snapshot->used; ++i) {
      const auto& m = snapshot->messages[i];
      if (m.severity != level) continue;
      if (level <= D3D12_MESSAGE_SEVERITY_ERROR) g_state.infoQueueHadError = true;
      w.Printf("[%s] id=%d x%u %s\r\n", MessageSeverityName(m.severity), m.id, m.count, m.text);
    }
  }
}

void WriteInfoQueue(Writer& w, ID3D12Device* device, bool clear) {
  Microsoft::WRL::ComPtr<ID3D12InfoQueue> queue;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) { w.Line("InfoQueue unavailable"); return; }
  w.Printf("InfoQueue: callback=%d stored=%llu discarded=%llu\r\n", listening,
           queue->GetNumStoredMessages(), queue->GetNumMessagesDiscardedByMessageCountLimit());
  if (!listening) Drain(queue.Get());
  WriteValidation(w);
  if (clear) queue->ClearStoredMessages();
}
