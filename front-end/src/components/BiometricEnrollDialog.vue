<script setup>
import { computed, reactive, ref, watch } from 'vue'
import api, { apiMessage } from '../api/client'
import DeviceStreamPanel from './DeviceStreamPanel.vue'
import { useToast } from 'primevue/usetoast'
import { Camera, Fingerprint, Plus, ScanFace, Trash2, UserRound } from '@lucide/vue'

const props = defineProps({
  visible: { type: Boolean, default: false },
  deviceId: { type: String, default: '' },
  initialSlot: { type: Number, default: null },
  existingSlots: { type: Array, default: () => [] },
})

const emit = defineEmits(['update:visible', 'saved'])
const toast = useToast()

const devices = ref([])
const users = ref([])
const slots = ref([])
const targetDeviceId = ref('')
const slotIndex = ref(0)
const userMode = ref('new')
const selectedUserId = ref('')
const activeModality = ref('face')
const capturing = ref(false)
const saving = ref(false)

const userForm = reactive({
  full_name: '',
  employee_code: '',
  email: '',
  phone: '',
  department: '',
  notes: '',
})

const faceSamples = ref([])
const palmSamples = ref([])

const modalVisible = computed({
  get: () => props.visible,
  set: (value) => emit('update:visible', value),
})

const selectedDevice = computed(() => devices.value.find((item) => item.id === targetDeviceId.value) || null)
const isDeviceOnline = computed(() => Boolean(selectedDevice.value?.is_active && selectedDevice.value?.status === 'online'))

const slotOptions = computed(() => {
  const list = slots.value.length === 5
    ? slots.value
    : Array.from({ length: 5 }, (_, idx) => ({ slot_index: idx, occupied: false, user: null }))
  return list.map((slot) => {
    const roleLabel = slot.slot_index === 0 ? 'Chủ nhà' : `Người nhà ${slot.slot_index}`
    const ownerText = slot.occupied && slot.user?.full_name ? `Đang lưu: ${slot.user.full_name}` : 'Còn trống'
    return {
      label: `Slot ${slot.slot_index} · ${roleLabel} (${ownerText})`,
      value: slot.slot_index,
    }
  })
})

const resetUserForm = () => {
  Object.assign(userForm, {
    full_name: '',
    employee_code: '',
    email: '',
    phone: '',
    department: '',
    notes: '',
  })
}

const applySlotDefaults = (slotNum) => {
  const current = slots.value.find((s) => s.slot_index === slotNum)
  if (current?.occupied && current.user_id) {
    userMode.value = 'existing'
    selectedUserId.value = current.user_id
  } else {
    userMode.value = 'new'
    selectedUserId.value = ''
  }
}

const loadSlotsForDevice = async (devId) => {
  if (!devId) {
    slots.value = []
    return
  }
  if (props.deviceId === devId && props.existingSlots?.length === 5) {
    slots.value = props.existingSlots
    return
  }
  try {
    const { data } = await api.get(`/devices/${devId}/biometrics`)
    slots.value = data.data?.slots || []
  } catch {
    slots.value = []
  }
}

const loadContext = async () => {
  try {
    const [devicesRes, usersRes] = await Promise.all([
      api.get('/devices', { params: { limit: 100, is_active: true } }),
      api.get('/users', { params: { limit: 100, is_active: true } }),
    ])
    devices.value = devicesRes.data.data || []
    users.value = (usersRes.data.data || []).map((user) => ({
      label: `${user.full_name}${user.employee_code ? ` · ${user.employee_code}` : ''}`,
      value: user.id,
    }))

    const initialDev = props.deviceId || devices.value.find((d) => d.status === 'online')?.id || devices.value[0]?.id || ''
    targetDeviceId.value = initialDev
    await loadSlotsForDevice(initialDev)

    if (props.initialSlot !== null && props.initialSlot >= 0 && props.initialSlot <= 4) {
      slotIndex.value = props.initialSlot
    } else {
      const firstEmpty = slots.value.find((s) => !s.occupied)
      slotIndex.value = firstEmpty ? firstEmpty.slot_index : 0
    }
    applySlotDefaults(slotIndex.value)
  } catch (requestError) {
    toast.add({ severity: 'error', summary: 'Không tải được dữ liệu', detail: apiMessage(requestError), life: 4000 })
  }
}

watch(() => props.visible, (open) => {
  if (!open) return
  faceSamples.value = []
  palmSamples.value = []
  resetUserForm()
  activeModality.value = 'face'
  loadContext()
})

watch(targetDeviceId, async (nextId, prevId) => {
  if (!props.visible || !nextId || nextId === prevId) return
  await loadSlotsForDevice(nextId)
})

watch(slotIndex, (nextSlot) => {
  if (!props.visible) return
  applySlotDefaults(nextSlot)
})

const captureSample = async (modality) => {
  activeModality.value = modality
  const list = modality === 'face' ? faceSamples : palmSamples
  if (list.value.length >= 5) {
    toast.add({ severity: 'warn', summary: 'Đã đủ 5 mẫu', detail: 'Mỗi loại lưu tối đa 5 mẫu. Hãy xóa bớt nếu muốn chụp lại.', life: 3500 })
    return
  }
  if (!targetDeviceId.value || !isDeviceOnline.value) {
    toast.add({ severity: 'warn', summary: 'Thiết bị chưa sẵn sàng', detail: 'ESP32-CAM phải đang trực tuyến để chụp ảnh.', life: 3500 })
    return
  }

  capturing.value = true
  try {
    const { data } = await api.post(`/devices/${targetDeviceId.value}/biometrics/capture`, {
      modality,
      slot_index: slotIndex.value,
    }, { timeout: 28_000 })
    const result = data.data
    if (!Array.isArray(result?.vector) || !result.vector.length) {
      throw new Error('ESP32-CAM không trả về vector đặc trưng')
    }
    list.value.push({
      vector: result.vector,
      dim: result.dim || result.vector.length,
      quality: result.quality,
      capturedAt: new Date().toLocaleTimeString('vi-VN'),
    })
    toast.add({
      severity: 'success',
      summary: `Đã thu mẫu ${modality === 'face' ? 'khuôn mặt' : 'lòng bàn tay'}`,
      detail: result.quality != null ? `Chất lượng ảnh: ${Math.round(result.quality * 100)}%` : 'Đã trích xuất vector đặc trưng.',
      life: 2800,
    })
  } catch (requestError) {
    const status = requestError?.response?.status
    const fallback = status ? `Không thể chụp mẫu (HTTP ${status})` : 'Không thể hoàn tất yêu cầu'
    toast.add({ severity: 'error', summary: 'Chụp mẫu thất bại', detail: apiMessage(requestError, fallback), life: 4500 })
  } finally {
    capturing.value = false
  }
}

const removeSample = (modality, index) => {
  const list = modality === 'face' ? faceSamples : palmSamples
  list.value.splice(index, 1)
}

const submit = async () => {
  if (!targetDeviceId.value) {
    toast.add({ severity: 'warn', summary: 'Thiếu thiết bị', detail: 'Hãy chọn ESP32-CAM cần lưu dữ liệu.', life: 3000 })
    return
  }
  if (userMode.value === 'new' && !userForm.full_name.trim()) {
    toast.add({ severity: 'warn', summary: 'Thiếu họ tên', detail: 'Vui lòng nhập họ tên chủ nhà / người nhà.', life: 3000 })
    return
  }
  if (userMode.value === 'existing' && !selectedUserId.value) {
    toast.add({ severity: 'warn', summary: 'Chưa chọn người dùng', detail: 'Hãy chọn người dùng có sẵn hoặc chuyển sang tạo mới.', life: 3000 })
    return
  }
  if (!faceSamples.value.length && !palmSamples.value.length) {
    toast.add({ severity: 'warn', summary: 'Chưa có mẫu sinh trắc', detail: 'Hãy chụp ít nhất 1 mẫu khuôn mặt hoặc lòng bàn tay.', life: 3500 })
    return
  }

  saving.value = true
  try {
    const body = {
      face_vectors: faceSamples.value.map((s) => s.vector),
      palm_vectors: palmSamples.value.map((s) => s.vector),
    }
    if (userMode.value === 'existing') {
      body.user_id = selectedUserId.value
    } else {
      body.user = {
        full_name: userForm.full_name.trim(),
        employee_code: userForm.employee_code.trim() || null,
        email: userForm.email.trim() || null,
        phone: userForm.phone.trim() || null,
        department: userForm.department.trim() || null,
        notes: userForm.notes.trim() || null,
      }
    }

    await api.put(`/devices/${targetDeviceId.value}/biometrics/slots/${slotIndex.value}`, body)
    toast.add({
      severity: 'success',
      summary: 'Đăng ký thành công',
      detail: `Đã lưu thông tin vào Slot ${slotIndex.value} và gửi đồng bộ xuống ESP32-CAM.`,
      life: 4000,
    })
    emit('saved')
    modalVisible.value = false
  } catch (requestError) {
    toast.add({ severity: 'error', summary: 'Không thể lưu đăng ký', detail: apiMessage(requestError), life: 4500 })
  } finally {
    saving.value = false
  }
}
</script>

<template>
  <Dialog
    v-model:visible="modalVisible"
    modal
    header="Đăng ký thông tin & sinh trắc học trên ESP32-CAM"
    :style="{ width: 'min(980px, calc(100vw - 24px))' }"
    class="enroll-dialog"
  >
    <div class="enroll-modal-grid">
      <div class="enroll-col">
        <div
          v-if="!deviceId"
          class="form-field"
        >
          <label for="bio-device">Thiết bị ESP32-CAM *</label>
          <Select
            id="bio-device"
            v-model="targetDeviceId"
            :options="devices.map((d) => ({ label: `${d.device_name} (${d.status === 'online' ? 'Trực tuyến' : 'Ngoại tuyến'})`, value: d.id }))"
            option-label="label"
            option-value="value"
            placeholder="Chọn thiết bị"
          />
        </div>

        <div class="form-field">
          <label for="bio-slot">Vị trí bộ nhớ trên ESP32-CAM (tối đa 5 người) *</label>
          <Select
            id="bio-slot"
            v-model="slotIndex"
            :options="slotOptions"
            option-label="label"
            option-value="value"
          />
        </div>

        <div class="user-mode-switch">
          <button
            type="button"
            class="mode-tab"
            :class="{ active: userMode === 'new' }"
            @click="userMode = 'new'"
          >
            <Plus :size="14" /> Tạo người mới
          </button>
          <button
            type="button"
            class="mode-tab"
            :class="{ active: userMode === 'existing' }"
            @click="userMode = 'existing'"
          >
            <UserRound :size="14" /> Chọn người đã có
          </button>
        </div>

        <div
          v-if="userMode === 'existing'"
          class="form-field"
        >
          <label for="bio-existing-user">Người dùng đã tạo *</label>
          <Select
            id="bio-existing-user"
            v-model="selectedUserId"
            :options="users"
            option-label="label"
            option-value="value"
            placeholder="Chọn chủ nhà hoặc người nhà"
          />
        </div>

        <div
          v-else
          class="resource-form enroll-user-form"
        >
          <div class="form-field form-field-wide">
            <label for="bio-full-name">Họ và tên * ({{ slotIndex === 0 ? 'Chủ nhà' : 'Người nhà' }})</label>
            <InputText
              id="bio-full-name"
              v-model="userForm.full_name"
              placeholder="Ví dụ: Nguyễn Văn A"
            />
          </div>
          <div class="form-field">
            <label for="bio-code">Mã thành viên</label>
            <InputText
              id="bio-code"
              v-model="userForm.employee_code"
              placeholder="CN-01 / NN-02"
            />
          </div>
          <div class="form-field">
            <label for="bio-phone">Số điện thoại</label>
            <InputText
              id="bio-phone"
              v-model="userForm.phone"
            />
          </div>
          <div class="form-field">
            <label for="bio-email">Email</label>
            <InputText
              id="bio-email"
              v-model="userForm.email"
              type="email"
            />
          </div>
          <div class="form-field">
            <label for="bio-dept">Quan hệ / Phòng ban</label>
            <InputText
              id="bio-dept"
              v-model="userForm.department"
              placeholder="Gia đình / Chủ hộ"
            />
          </div>
        </div>

        <div class="form-note">
          <Fingerprint :size="16" />
          <span>Khuyến nghị chụp 3–5 mẫu khuôn mặt và 3–5 mẫu lòng bàn tay ở các góc nghiêng nhẹ khác nhau để đạt độ chính xác cao nhất.</span>
        </div>
      </div>

      <div class="enroll-col">
        <DeviceStreamPanel
          v-if="targetDeviceId"
          :device-id="targetDeviceId"
          :online="isDeviceOnline"
          :overlay-mode="activeModality"
          :auto-start="visible && isDeviceOnline"
          compact
        />

        <div class="capture-section">
          <div class="capture-header">
            <div>
              <strong>Khuôn mặt ({{ faceSamples.length }}/5 mẫu)</strong>
              <small>Ngưỡng nhận diện: 0.85</small>
            </div>
            <Button
              type="button"
              :label="capturing && activeModality === 'face' ? 'Đang chụp...' : 'Chụp khuôn mặt'"
              class="button-secondary"
              :disabled="!isDeviceOnline || capturing || faceSamples.length >= 5"
              :loading="capturing && activeModality === 'face'"
              @click="captureSample('face')"
            >
              <template #icon>
                <ScanFace :size="15" />
              </template>
            </Button>
          </div>
          <div
            v-if="faceSamples.length"
            class="sample-chip-list"
          >
            <div
              v-for="(sample, idx) in faceSamples"
              :key="`face-${idx}`"
              class="sample-chip"
            >
              <span>Mặt #{{ idx + 1 }} <small v-if="sample.quality != null">· {{ Math.round(sample.quality * 100) }}%</small></span>
              <button
                type="button"
                aria-label="Xóa mẫu"
                @click="removeSample('face', idx)"
              >
                <Trash2 :size="13" />
              </button>
            </div>
          </div>
          <div
            v-else
            class="sample-empty"
          >
            Chưa có mẫu khuôn mặt nào.
          </div>
        </div>

        <div class="capture-section">
          <div class="capture-header">
            <div>
              <strong>Lòng bàn tay ({{ palmSamples.length }}/5 mẫu)</strong>
              <small>Ngưỡng nhận diện: 0.80</small>
            </div>
            <Button
              type="button"
              :label="capturing && activeModality === 'palm' ? 'Đang chụp...' : 'Chụp lòng bàn tay'"
              class="button-secondary"
              :disabled="!isDeviceOnline || capturing || palmSamples.length >= 5"
              :loading="capturing && activeModality === 'palm'"
              @click="captureSample('palm')"
            >
              <template #icon>
                <Camera :size="15" />
              </template>
            </Button>
          </div>
          <div
            v-if="palmSamples.length"
            class="sample-chip-list"
          >
            <div
              v-for="(sample, idx) in palmSamples"
              :key="`palm-${idx}`"
              class="sample-chip"
            >
              <span>Tay #{{ idx + 1 }} <small v-if="sample.quality != null">· {{ Math.round(sample.quality * 100) }}%</small></span>
              <button
                type="button"
                aria-label="Xóa mẫu"
                @click="removeSample('palm', idx)"
              >
                <Trash2 :size="13" />
              </button>
            </div>
          </div>
          <div
            v-else
            class="sample-empty"
          >
            Chưa có mẫu lòng bàn tay nào.
          </div>
        </div>
      </div>
    </div>

    <div class="dialog-actions">
      <Button
        type="button"
        label="Đóng"
        class="button-secondary"
        @click="modalVisible = false"
      />
      <Button
        type="button"
        label="Lưu & Đồng bộ xuống ESP32-CAM"
        class="button-primary"
        :loading="saving"
        @click="submit"
      />
    </div>
  </Dialog>
</template>
