import { useState } from 'react';
import { KeyboardAvoidingView, Modal, Platform, Pressable, ScrollView, StyleSheet, TextInput, View } from 'react-native';
import { Colors } from '@/constants/theme';
import { useSettings } from '@/context/settings-context';
import { supabase } from '@/services/supabase';
import { ThemedText } from './themed-text';

type Props = { initialEmail: string; onClose: () => void; onSuccess: (email: string) => void };

export function StaffActivationModal({ initialEmail, onClose, onSuccess }: Props) {
  const { effectiveTheme } = useSettings();
  const colors = Colors[effectiveTheme];
  const [email, setEmail] = useState(initialEmail.includes('@') ? initialEmail : '');
  const [code, setCode] = useState('');
  const [password, setPassword] = useState('');
  const [confirm, setConfirm] = useState('');
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState('');

  async function submit(action: 'request' | 'activate') {
    if (busy) return;
    const address = email.trim().toLowerCase();
    if (!/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(address)) { setMessage('Enter the email on your staff account.'); return; }
    if (action === 'activate') {
      if (!/^\d{6,10}$/.test(code.trim())) { setMessage('Enter the temporary password from your email.'); return; }
      if (password.length < 8 || password === code.trim() || password !== confirm) {
        setMessage('Use a different password of at least 8 characters and confirm it.'); return;
      }
    }
    setBusy(true);
    setMessage(action === 'request' ? 'Requesting a temporary password…' : 'Activating your account…');
    try {
      const { data, error } = await supabase.functions.invoke('activate-staff', {
        body: { action, email: address, ...(action === 'activate' ? { code: code.trim(), password } : {}) }, timeout: 20000,
      });
      if (error) {
        const body = await error.context?.json?.().catch(() => null);
        setMessage(typeof body?.error === 'string' ? body.error : 'Activation could not be confirmed. Try again.');
      } else if (action === 'activate' && data?.activated === true) {
        onSuccess(address);
      } else if (action === 'request' && data?.accepted === true) {
        setCode('');
        setMessage('If your account is awaiting activation, check your inbox for a new temporary password.');
      } else setMessage('Activation could not be confirmed. Try again.');
    } catch { setMessage('Activation could not be confirmed. Try again.'); }
    finally { setBusy(false); }
  }

  const input = [styles.input, { borderColor: colors.inputBorder, color: colors.text }];
  return (
    <Modal transparent visible onRequestClose={() => { if (!busy) onClose(); }}>
      <KeyboardAvoidingView style={styles.overlay} behavior={Platform.OS === 'ios' ? 'padding' : undefined}>
        <View style={[styles.panel, { backgroundColor: colors.backgroundElement }]} accessibilityViewIsModal>
          <ScrollView keyboardShouldPersistTaps="handled" contentContainerStyle={styles.fields}>
            <ThemedText type="title">Activate staff account</ThemedText>
            <ThemedText>Enter the temporary password sent to your email and choose a new password.</ThemedText>
            <ThemedText>Email address</ThemedText>
            <TextInput accessibilityLabel="Email address" autoCapitalize="none" autoComplete="email" keyboardType="email-address" value={email} onChangeText={setEmail} style={input} editable={!busy} maxLength={254} />
            <ThemedText>Temporary password</ThemedText>
            <TextInput accessibilityLabel="Temporary password" autoComplete="one-time-code" keyboardType="number-pad" value={code} onChangeText={setCode} style={input} editable={!busy} maxLength={10} />
            <ThemedText>New password</ThemedText>
            <TextInput accessibilityLabel="New password" secureTextEntry autoComplete="new-password" value={password} onChangeText={setPassword} style={input} editable={!busy} maxLength={1024} />
            <ThemedText>Confirm new password</ThemedText>
            <TextInput accessibilityLabel="Confirm new password" secureTextEntry autoComplete="new-password" value={confirm} onChangeText={setConfirm} style={input} editable={!busy} maxLength={1024} />
            {!!message && <ThemedText accessibilityLiveRegion="polite">{message}</ThemedText>}
            <Pressable accessibilityRole="button" accessibilityState={{ disabled: busy, busy }} disabled={busy} onPress={() => void submit('activate')} style={[styles.button, { backgroundColor: colors.primaryFill }]}>
              <ThemedText style={{ color: colors.onPrimary, fontWeight: '700' }}>Activate account</ThemedText>
            </Pressable>
            <Pressable accessibilityRole="button" disabled={busy} onPress={() => void submit('request')} style={styles.button}>
              <ThemedText style={{ color: colors.emerald }}>Send a new temporary password</ThemedText>
            </Pressable>
            <Pressable accessibilityRole="button" disabled={busy} onPress={onClose} style={styles.button}><ThemedText>Back to sign in</ThemedText></Pressable>
          </ScrollView>
        </View>
      </KeyboardAvoidingView>
    </Modal>
  );
}

const styles = StyleSheet.create({
  overlay: { flex: 1, justifyContent: 'center', alignItems: 'center', backgroundColor: '#0009', padding: 16 },
  panel: { width: '100%', maxWidth: 440, maxHeight: '95%', borderRadius: 20 },
  fields: { padding: 20, gap: 8 },
  input: { minHeight: 44, borderWidth: 1, borderRadius: 10, paddingHorizontal: 12 },
  button: { minHeight: 44, justifyContent: 'center', alignItems: 'center', borderRadius: 10, paddingHorizontal: 10 },
});
