output "server_url" {
  description = "Put this in SERVER_URL in gateway.ino"
  value       = "http://${aws_eip.server.public_ip}:${var.port}"
}

output "dashboard_url" {
  value = "http://${aws_eip.server.public_ip}:${var.port}/"
}

output "instance_id" {
  description = "Shell access: aws ssm start-session --target <id>"
  value       = aws_instance.server.id
}
